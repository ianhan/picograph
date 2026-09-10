"""Execute real Thumb instructions and PIO instructions for ISA byte writes.

Unicorn provides architectural execution, not timing. TimingModel estimates
instruction costs; peripheral operations take effect at instruction issue and
the PIO/host advance over that instruction's modeled duration. This deliberate
abstraction excludes sub-instruction bus phases and core-0 SRAM arbitration.
"""
from collections import Counter
from dataclasses import dataclass
import json
from pathlib import Path
import re
import struct

from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
import unicorn as u
import unicorn.arm_const as arm

from .elf import Firmware
from .pio import Pio
from .timing import TimingModel


class UnsupportedPeripheral(RuntimeError):
    pass


class ItInstruction:
    """Correct standalone disassembler flag metadata for a passing IT slot."""
    def __init__(self, instruction):
        self.instruction = instruction
        self.update_flags = instruction.update_flags
        if (instruction.size == 2 and instruction.update_flags and
                instruction.mnemonic not in ('cmp', 'cmn', 'tst')):
            self.update_flags = False

    def __getattr__(self, name):
        return getattr(self.instruction, name)

    def regs_access(self):
        reads, writes = self.instruction.regs_access()
        if not self.update_flags:
            writes = [r for r in writes if self.instruction.reg_name(r) not in ('apsr', 'cpsr')]
        return reads, writes


REG_NAMES = [f"r{i}" for i in range(13)] + ["sp", "lr", "pc"]
REG_IDS = [getattr(arm, f"UC_ARM_REG_R{i}") for i in range(13)] + [
    arm.UC_ARM_REG_SP, arm.UC_ARM_REG_LR, arm.UC_ARM_REG_PC]


@dataclass
class HostTiming:
    # These are configurable experiment inputs, NOT measured Pentium timings.
    ready_period: float = 43.2   # 8.333 MHz in 360 MHz system clocks
    minimum_strobe: int = 180
    idle_clocks: int = 45
    first_start: int = 160
    # Completion phase after readiness has been accepted; zero retains the
    # original immediate-release experiment. This is not a measured chipset
    # constant and does not alter the independently configured inter-cycle gap.
    ready_to_release_clocks: int = 0


class Simulation:
    def __init__(self, elf, scenario="doom-back", writes=64, plane=0,
                 host_timing=None, timing=None):
        self.firmware = Firmware(Path(elf))
        self.uc = u.Uc(u.UC_ARCH_ARM, u.UC_MODE_THUMB | u.UC_MODE_MCLASS)
        self.uc.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_M33)
        for address, size in ((0x10000000, 0x400000), (0x20000000, 0x83000),
                              (0x50200000, 0x1000), (0xe0000000, 0x100000),
                              (0x400b0000, 0x1000)):
            self.uc.mem_map(address, size)
        self.info = self.initialize_firmware(scenario, plane)
        self.scenario = scenario
        self.plane = plane
        self.requested_writes = writes
        self.host = host_timing or HostTiming()
        if self.host.ready_period <= 0 or min(self.host.minimum_strobe, self.host.idle_clocks) < 0:
            raise ValueError("Invalid host timing")
        if (not isinstance(self.host.ready_to_release_clocks, int) or
                self.host.ready_to_release_clocks < 0):
            raise ValueError("ready_to_release_clocks must be a nonnegative integer")
        self.timing = timing or TimingModel()
        self.decoder = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
        self.decoder.detail = True
        self.timing.target_width = lambda address: next(
            self.decoder.disasm(bytes(self.uc.mem_read(address, 4)), address, count=1)).size
        self.timing.assumptions['unaligned_branch_target'] = 'decoded'
        self.decoded = {}
        self.cycle = 0
        self.active = None
        self.transactions = []
        self.events = []
        self.accesses = []
        self.wait = False
        self.next_start = self.host.first_start
        self.completed = 0
        self.instructions = 0
        self.pcs = Counter()
        self.pending_callbacks = []
        callbacks = self.info.get("trace_callbacks")
        if callbacks is None:
            callbacks = {key: self.info[key] for key in ("vga_mem_write", "vga_vram_active")}
        self.regions = {key: int(value) & ~1 for key, value in callbacks.items()}
        self.vram = self.info.get("vram_address", 0)
        self.vram_size = self.info.get("vram_size", 0)
        self.dirty_tracker = self.info.get("vram_dirty")
        program_address = self.firmware.symbol('isa_bus_program_instructions')
        program_size = self.firmware.symbol_size('isa_bus_program_instructions')
        instructions = struct.unpack('<' + 'H' * (program_size//2),
                                     self.uc.mem_read(program_address, program_size))
        # Wrap settings come from this ELF's generated header, never a newly
        # assembled version of the working tree's possibly edited PIO source.
        header = (self.firmware.path.parent/'isa_iomem_picomem2.pio.h').read_text()
        wrap_target = int(re.search(r'#define isa_bus_wrap_target (\d+)', header)[1])
        wrap = int(re.search(r'#define isa_bus_wrap (\d+)', header)[1])
        self.pio = Pio(instructions, wrap_target=wrap_target, wrap=wrap)
        self.uc.hook_add(u.UC_HOOK_MEM_READ | u.UC_HOOK_MEM_WRITE, self.memory)
        self.uc.reg_write(arm.UC_ARM_REG_SP, 0x20080f00)
        self.uc.reg_write(arm.UC_ARM_REG_PC, int(self.info["bus_loop"]) | 1)
        self.uc.reg_write(arm.UC_ARM_REG_XPSR, 0x01000000)

    def initialize_firmware(self, scenario, plane):
        return self.firmware.initialize(
            self.uc, mode="chain4" if scenario == "chain4" else "doom",
            page="front" if scenario == "doom-front" else "back", plane=plane)

    def event(self, name, **fields):
        row = {"cycle": self.cycle, "event": name, **fields}
        self.events.append(row)
        if self.active is not None:
            self.active["events"].append(row)

    def host_tick(self):
        if self.active is None:
            if self.completed < self.requested_writes and self.cycle >= self.next_start:
                base = 0xa0000 if self.scenario in ("doom-front", "chain4") else 0xa4000
                self.active = {"index": self.completed,
                               "address": base + self.completed,
                               "data": (self.completed * 73 + 1) & 255,
                               "start": self.cycle, "events": [], "stores": []}
                self.event("memw_assert", address=self.active["address"], data=self.active["data"])
            return
        if "ready_accepted" not in self.active:
            elapsed = self.cycle - self.active["start"]
            sampled = int(self.cycle / self.host.ready_period) != int((self.cycle-1) / self.host.ready_period)
            if elapsed >= self.host.minimum_strobe and sampled and not self.wait:
                self.active["ready_accepted"] = self.cycle
                self.active["release_at"] = self.cycle + self.host.ready_to_release_clocks
                self.event("ready_accept", release_at=self.active["release_at"])
        # Ready acceptance is latched. A later ready transition does not start
        # another completion phase or retract the already accepted bus cycle.
        # Keep the address, data and MEMW active until the deadline is reached.
        if "release_at" in self.active and self.cycle >= self.active["release_at"]:
            self.event("memw_release")
            self.active["end"] = self.cycle
            self.verify_write(self.active)
            self.transactions.append(self.active)
            self.active = None
            self.completed += 1
            self.next_start = self.cycle + self.host.idle_clocks

    def pins(self):
        """Post-input-inversion physical GPIO snapshot for board mux V2."""
        address = self.active["address"] if self.active else 0
        data = self.active["data"] if self.active else 0
        control = 2 if self.active else 0  # MEMW active high after input inversion
        if self.pio.side == 3:
            low = (address >> 12) & 255
            high = control
        elif self.pio.side == 1:
            low = address & 255
            high = ((address >> 8) & 15) ^ 15
        elif self.pio.side == 2:
            low, high = data, control
        else:
            raise UnsupportedPeripheral(f"Unsupported ISA mux state {self.pio.side}")
        return ((low << 20) | (high << 28) |
                (self.pio.side << 32) | (int(self.wait) << 34))

    def advance(self, clocks):
        for _ in range(clocks):
            self.cycle += 1
            self.host_tick()
            old_rx = len(self.pio.rx)
            self.pio.tick(lambda: (self.pins() >> 16) & 0xffffffff)
            if len(self.pio.rx) > old_rx:
                self.event("pio_address_ready", raw=self.pio.rx[-1])

    def memory(self, uc, access, address, size, value, _):
        write = access == u.UC_MEM_WRITE
        self.accesses.append({"address": address, "size": size, "write": write})
        if write and self.vram <= address < self.vram + self.vram_size:
            self.event("vram_store", address=address-self.vram, value=value, size=size)
            if self.active is not None:
                self.active["stores"].append((address-self.vram, size, value))
        if write and self.dirty_tracker is not None:
            for bank in self.dirty_tracker["banks"]:
                for offset in range(size):
                    byte_address = address + offset
                    byte_value = (value >> (offset * 8)) & 255
                    fields = {"producer": bank["producer"], "value": byte_value,
                              "pc": uc.reg_read(arm.UC_ARM_REG_PC) & ~1}
                    if bank["flags_address"] <= byte_address < bank["flags_address"] + bank["flags_size"]:
                        self.event("dirty_block_store", block=byte_address-bank["flags_address"], **fields)
                    elif byte_address == bank["pending_address"]:
                        self.event("dirty_pending_store", **fields)
        if 0x20000000 <= address < 0x20083000 or 0x10000000 <= address < 0x10400000:
            return
        if address == 0x50200010 and write and size == 4:
            if len(self.pio.tx) >= 4:
                raise RuntimeError("PIO TX overflow: CPU writes unconditionally")
            self.pio.tx.append(value & 0xffffffff)
            self.event("pio_tx", value=value)
            return
        if address == 0x50200004 and not write and size == 4:
            value = (int(not self.pio.rx) << 8) | (int(not self.pio.tx) << 24)
            value |= (int(len(self.pio.rx) >= 4)) | (int(len(self.pio.tx) >= 4) << 16)
        elif address == 0x50200020 and not write and size == 4:
            if not self.pio.rx:
                raise RuntimeError("PIO RX underflow")
            value = self.pio.rx.popleft()
            self.event("pio_address_read", raw=value)
        elif address == 0xe0001004 and not write and size == 4:
            value = self.cycle & 0xffffffff
        elif address == 0x400b0028 and not write and size == 4:
            value = self.cycle // 360
        elif address in (0xe0001000, 0xe000edfc) and size == 4:
            return
        else:
            raise UnsupportedPeripheral(f"{'write' if write else 'read'} {address:#x}/{size} at PC {uc.reg_read(arm.UC_ARM_REG_PC):#x}")
        uc.mem_write(address, value.to_bytes(size, "little"))

    def verify_write(self, transaction):
        address, value = transaction["address"], transaction["data"]
        offset = address & 0xffff
        if self.scenario == "chain4":
            expected = ((offset & ~3) << 2) | (offset & 3)
        else:
            expected = (offset << 2) | self.plane
        actual = self.uc.mem_read(self.vram + expected, 1)[0]
        if actual != value:
            raise RuntimeError(f"ISA cycle released before correct byte stored: {transaction['index']} "
                               f"{address:#x} -> {expected:#x}: got {actual:#x}, expected {value:#x}")
        for stored, size, _ in transaction["stores"]:
            if stored != expected or size != 1:
                raise RuntimeError(f"Unexpected VRAM store {stored:#x}/{size}; expected {expected:#x}")
        transaction["vram_offset"] = expected

    def verify_dirty_publications(self, transaction):
        """Require fresh block and hint publications before releasing IOCHRDY.

        Previously set bytes do not establish publication for a later write:
        require executed stores in this transaction, after its VRAM stores.
        This checks the producer's architectural ordering, not a concurrent
        core-0 execution or physical memory-system timing.
        """
        if self.dirty_tracker is None:
            return
        last_store = {}
        published = {}
        pending = -1
        block_bytes = self.dirty_tracker["block_bytes"]
        for index, event in enumerate(transaction["events"]):
            if event["event"] == "vram_store":
                first = event["address"] // block_bytes
                last = (event["address"] + event["size"] - 1) // block_bytes
                for block in range(first, last + 1):
                    last_store[block] = index
            elif event["event"] == "dirty_block_store" and event["producer"] == 1:
                if event["value"]:
                    published[event["block"]] = index
            elif event["event"] == "dirty_pending_store" and event["producer"] == 1:
                if event["value"]:
                    pending = index
        bank = self.dirty_tracker["banks"][1]
        for block, stored_at in last_store.items():
            if not stored_at < published.get(block, -1) < pending:
                raise RuntimeError(f"Dirty publication missing or out of order before wait release: "
                                   f"transaction {transaction['index']}, block {block}")
            if self.uc.mem_read(bank["flags_address"] + block, 1)[0] == 0:
                raise RuntimeError(f"Dirty publication flag clear before wait release: block {block}")
            if self.uc.mem_read(bank["pending_address"], 1)[0] == 0:
                raise RuntimeError("Dirty publication pending hint clear before wait release")
        transaction["dirty_publication_verified"] = True
        transaction["dirty_blocks"] = sorted(last_store)

    def decode(self, pc):
        if pc not in self.decoded:
            insn = next(self.decoder.disasm(bytes(self.uc.mem_read(pc, 4)), pc, count=1), None)
            if insn is None:
                raise RuntimeError(f"Cannot decode instruction at {pc:#x}")
            self.decoded[pc] = insn
        return self.decoded[pc]

    def registers(self):
        regs = {name: self.uc.reg_read(reg) for name, reg in zip(REG_NAMES, REG_IDS)}
        regs.update(ip=regs['r12'], sl=regs['r10'], fp=regs['r11'])
        return regs

    def begin_instruction(self, pc, regs):
        self.pcs[pc] += 1
        self.instructions += 1
        for name, entry in self.regions.items():
            if pc == entry:
                self.event(name + "_enter", address=regs['r0'], data=regs['r1'])
                self.pending_callbacks.append((name, regs['lr'] & ~1))
        if self.pending_callbacks and pc == self.pending_callbacks[-1][1]:
            name, _ = self.pending_callbacks.pop()
            self.event(name + "_exit")
        self.accesses = []

    def execute_it(self, instruction):
        # Unicorn's count=1 executes a complete IT block. Its code hook visits
        # the IT and passing slots only; failed slots still consume a clock.
        # Observe the real executed slots without rewriting conditional ARM
        # instructions (which would change their flag-setting semantics).
        block = [instruction]
        address = instruction.address + instruction.size
        for _ in range(len(instruction.mnemonic) - 1):
            slot = self.decode(address)
            block.append(slot)
            address += slot.size
        indexes = {slot.address: i for i, slot in enumerate(block)}
        pending = None
        last_index = -1

        def finish_pending(next_pc):
            nonlocal pending
            if pending is not None:
                slot, before = pending
                self.advance(self.timing.cost(slot, before, next_pc, self.accesses))
                pending = None

        def skip_between(first, end):
            for i in range(first, end):
                slot = block[i]
                self.instructions += 1
                self.pcs[slot.address] += 1
                self.advance(self.timing.skipped(slot))

        def visit(uc, pc, size, _):
            nonlocal pending, last_index
            if pc not in indexes:
                raise RuntimeError(f"Unicorn executed outside IT block at {pc:#x}")
            index = indexes[pc]
            if index <= last_index:
                raise RuntimeError("Unexpected IT execution order")
            finish_pending(block[last_index].address + block[last_index].size if last_index >= 0 else pc)
            skip_between(last_index + 1, index)
            regs = self.registers()
            if index:
                self.begin_instruction(pc, regs)
            else:
                self.accesses = []  # IT was already counted by step().
            pending = (ItInstruction(block[index]) if index else block[index], regs)
            last_index = index

        hook = self.uc.hook_add(u.UC_HOOK_CODE, visit)
        try:
            self.uc.emu_start(instruction.address | 1, 0, count=1)
            next_pc = self.uc.reg_read(arm.UC_ARM_REG_PC) & ~1
            finish_pending(next_pc)
            skip_between(last_index + 1, len(block))
        finally:
            self.uc.hook_del(hook)

    def step(self):
        pc = self.uc.reg_read(arm.UC_ARM_REG_PC) & ~1
        insn = self.decode(pc)
        regs = self.registers()
        self.begin_instruction(pc, regs)
        if insn.mnemonic.startswith('it'):
            self.execute_it(insn)
            return
        raw = bytes(insn.bytes)
        h0 = int.from_bytes(raw[:2], "little")
        h1 = int.from_bytes(raw[2:], "little") if len(raw) == 4 else 0
        if h0 == 0xee10 and (h1 & 0x0fff) == 0x0018:
            self.uc.reg_write(REG_IDS[h1 >> 12], self.pins() & 0xffffffff)
            self.uc.reg_write(arm.UC_ARM_REG_PC, pc + 4)
        elif (h0 & 0xfff0) == 0xec40 and (h1 & 0x0fff) == 0x0040:
            pin = regs[REG_NAMES[h1 >> 12]]
            level = bool(regs[REG_NAMES[h0 & 15]])
            if pin != 34:
                raise UnsupportedPeripheral(f"Unexpected GPIO output {pin}")
            if level != self.wait:
                if not level and self.active is not None:
                    self.verify_dirty_publications(self.active)
                self.wait = level
                self.event("wait_assert" if level else "wait_release")
            self.uc.reg_write(arm.UC_ARM_REG_PC, pc + 4)
        else:
            try:
                self.uc.emu_start(pc | 1, 0, count=1)
            except u.UcError as error:
                raise RuntimeError(f"{pc:#x}: {insn.mnemonic} {insn.op_str}: {error}") from error
        next_pc = self.uc.reg_read(arm.UC_ARM_REG_PC) & ~1
        cost = self.timing.cost(insn, regs, next_pc, self.accesses)
        self.advance(cost)

    def run(self):
        while self.completed < self.requested_writes:
            if self.instructions >= self.requested_writes * 2000 + 10000:
                raise RuntimeError(f"Transaction made no progress at {self.cycle} clocks, "
                                   f"PC={self.uc.reg_read(arm.UC_ARM_REG_PC):#x}, PIOpc={self.pio.pc}, "
                                   f"tx={list(self.pio.tx)}, rx={list(self.pio.rx)}")
            self.step()
        totals = Counter()
        for tx in self.transactions:
            events = {e['event']: e['cycle'] for e in tx['events']}
            tx['strobe_clocks'] = tx['end'] - tx['start']
            tx['wait_clocks'] = events.get('wait_release', 0) - events.get('wait_assert', 0)
            tx['handler_clocks'] = events.get('vga_mem_write_exit', 0) - events.get('vga_mem_write_enter', 0)
            for key in ('strobe_clocks','wait_clocks','handler_clocks'):
                totals[key] += tx[key]
        span = self.transactions[-1]['end'] - self.transactions[0]['start']
        profile = None
        if 'picograph_perf' in self.info:
            words = struct.unpack('<63I', self.uc.mem_read(self.info['picograph_perf'], 252))
            profile = {'calls': words[59], 'samples': words[60],
                       'sample_mean_ns': words[61] / words[60] / .36 if words[60] else None}
        return {"elf": str(self.firmware.path), "scenario": self.scenario, "plane": self.plane,
                "writes": self.completed, "instructions": self.instructions,
                "clock_hz": 360000000, "host_timing": vars(self.host),
                "modeled_mean_ns": {k: v / self.completed / .36 for k,v in totals.items()},
                "modeled_bytes_per_ms": self.completed * 360000 / span,
                "modeled_profile_handler": profile,
                "timing_assumptions": self.timing.assumptions,
                "instruction_cost_totals": dict(self.timing.totals),
                "physical_dirty_tracker": self.dirty_tracker,
                "transactions": self.transactions,
                "pc_counts": {hex(k): v for k,v in self.pcs.most_common()},
                "limitation": "Functional compiled-firmware/PIO replay with estimated CPU timing and configurable host timing; not a cycle-accurate RP2350 or Pentium simulation."}
