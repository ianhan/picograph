"""Replay paired ISA I/O writes through the actual PSX firmware and PIO.

Core 0 is not executed. The finite stream fits in the real command ring, and
the result checks the words that core 1 publishes. An optional delay on XIP
data reads models a stalled flash access, not a measured QMI/cache latency.
"""
import struct

import unicorn as u
import unicorn.arm_const as arm

from .simulation import HostTiming, Simulation


def upload_words(payload_words=64):
    # GP1 reset/display enable followed by a one-row CPU-to-VRAM transfer.
    if not 1 <= payload_words <= 512:
        raise ValueError("payload_words must be 1..512")
    words = [(True, 0), (True, 0x03000000),
             (False, 0xA0000000), (False, 0x00000280),
             (False, 0x00010000 | (payload_words * 2 & 1023))]
    words.extend((False, ((i * 0x1234567) ^ 0x89ABCDEF) & 0xFFFFFFFF)
                 for i in range(payload_words))
    return words


class PsxSimulation(Simulation):
    def __init__(self, elf, words=None, *, host_timing=None, xip_read_delay=0,
                 io_base=0x1340, legacy_alias_decode=False):
        if xip_read_delay < 0:
            raise ValueError("xip_read_delay must be nonnegative")
        self.words = list(upload_words() if words is None else words)
        if not self.words or len(self.words) >= 8192 - 16:
            raise ValueError("The undrained fixture must fit in the command ring")
        self.io_base = io_base
        self.legacy_alias_decode = legacy_alias_decode
        self.bus_bytes = []
        for gp1, word in self.words:
            base = io_base + (4 if gp1 else 0)
            self.bus_bytes.extend([(base + 2, word >> 16 & 255),
                                   (base + 3, word >> 24 & 255),
                                   (base, word & 255),
                                   (base + 1, word >> 8 & 255)])
        self.xip_read_delay = xip_read_delay
        self.xip_reads = []
        self.received = []
        super().__init__(elf, "psx", writes=len(self.bus_bytes),
                         host_timing=host_timing or HostTiming())

    def initialize_firmware(self, scenario, plane):
        for address, data, memsz in self.firmware.segments:
            if data:
                self.uc.mem_write(address, data)
            if memsz > len(data):
                self.uc.mem_write(address + len(data), bytes(memsz - len(data)))
        # Invoke the real registration function, so newly added RAM dispatch
        # metadata is initialized by production code, without fixture offsets.
        entry = self.firmware.symbol("register_io_trap")
        trap = self.firmware.symbol("io_traps")
        stop = 0x20080FF0
        self.uc.reg_write(arm.UC_ARM_REG_SP, 0x20080F00)
        self.uc.reg_write(arm.UC_ARM_REG_R0, trap)
        self.uc.reg_write(arm.UC_ARM_REG_LR, stop | 1)
        self.uc.emu_start(entry | 1, stop, count=10000)
        if self.uc.reg_read(arm.UC_ARM_REG_PC) != stop or self.uc.reg_read(arm.UC_ARM_REG_R0) != 0:
            raise RuntimeError("Actual register_io_trap did not return Ok")
        self.queue_fields = {name: self.firmware.field("dtl::state", name)
                             for name in ("cmd_head", "cmd_ring")}
        try:
            self.firmware.symbol("picograph_psx_debug")
            self.queue_fields["cmd_dropped"] = self.firmware.field("dtl::state", "cmd_dropped")
        except KeyError:
            pass
        return {"bus_loop": self.firmware.symbol("picograph_bus_loop"),
                "trace_callbacks": {"psx_io_write": self.firmware.symbol("psx_io_write")}}

    def host_tick(self):
        if self.active is None:
            if self.completed < self.requested_writes and self.cycle >= self.next_start:
                address, data = self.bus_bytes[self.completed]
                self.active = {"index": self.completed, "address": address, "data": data,
                               "start": self.cycle, "events": [], "stores": []}
                self.event("iow_assert", address=address, data=data)
            return
        if "ready_accepted" not in self.active:
            elapsed = self.cycle - self.active["start"]
            sampled = int(self.cycle / self.host.ready_period) != int((self.cycle - 1) / self.host.ready_period)
            if elapsed >= self.host.minimum_strobe and sampled and not self.wait:
                self.active["ready_accepted"] = self.cycle
                self.active["release_at"] = self.cycle + self.host.ready_to_release_clocks
                self.event("ready_accept", release_at=self.active["release_at"])
        if "release_at" in self.active and self.cycle >= self.active["release_at"]:
            self.event("iow_release")
            self.active["end"] = self.cycle
            self.transactions.append(self.active)
            self.active = None
            self.completed += 1
            self.next_start = self.cycle + self.host.idle_clocks

    def pins(self):
        # Use the exact same mux mapping as the memory simulator, changing
        # only the asserted strobe from MEMW to IOW.
        pins = super().pins()
        if self.active and self.pio.side in (2, 3):
            pins = pins & ~0xF0000000 | 0x80000000
        return pins

    def begin_instruction(self, pc, regs):
        super().begin_instruction(pc, regs)
        if pc == self.regions["psx_io_write"]:
            self.received.append({"cycle": self.cycle, "port": regs["r0"],
                                  "data": regs["r1"], "wait": self.wait})

    def memory(self, uc, access, address, size, value, user):
        if access == u.UC_MEM_READ and 0x10000000 <= address < 0x10400000:
            self.xip_reads.append({"cycle": self.cycle, "address": address,
                                   "wait": self.wait, "pc": uc.reg_read(arm.UC_ARM_REG_PC)})
            self.advance(self.xip_read_delay)
        super().memory(uc, access, address, size, value, user)

    def run(self):
        # Continue past the final host strobe to include any late callback.
        drain_until = None
        while drain_until is None or self.cycle < drain_until:
            if self.instructions >= self.requested_writes * 2000 + 10000:
                raise RuntimeError("PSX ISA replay stopped making progress")
            self.step()
            if self.completed == self.requested_writes and drain_until is None:
                drain_until = self.cycle + 2000
        def field(name):
            address, size = self.queue_fields[name]
            return bytes(self.uc.mem_read(address, size))
        head = int.from_bytes(field("cmd_head"), "little")
        dropped = int.from_bytes(field("cmd_dropped"), "little") if "cmd_dropped" in self.queue_fields else None
        queued = list(struct.unpack('<' + 'Q' * head, field("cmd_ring")[:head * 8]))
        expected_words = [word | (int(gp1) << 32) for gp1, word in self.words]
        if not self.legacy_alias_decode and self.io_base != 0x1340:
            expected_words = []
        expected_bytes = [(port & (0x3ff if self.legacy_alias_decode else 0xffff), data)
                          for port, data in self.bus_bytes]
        actual_bytes = [(item["port"], item["data"]) for item in self.received]
        return {"elf": str(self.firmware.path), "host_timing": vars(self.host),
                "xip_read_delay": self.xip_read_delay, "io_base": self.io_base,
                "expected_bytes": len(expected_bytes), "received_bytes": len(actual_bytes),
                "bytes_match": actual_bytes == expected_bytes,
                "expected_words": expected_words, "queued_words": queued,
                "words_match": queued == expected_words, "cmd_dropped": dropped,
                "xip_reads_before_wait": [item for item in self.xip_reads if not item["wait"]],
                "received": self.received, "transactions": self.transactions,
                "limitation": "Actual compiled core-1/PIO execution, estimated CPU timing; injected XIP stalls and host timing are assumptions, not hardware measurements. Core 0 is not simulated."}
