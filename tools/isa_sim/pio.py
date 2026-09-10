"""Clocked interpreter for the production PICOMEM2 ISA PIO state machine.

Configuration is the one in isa_iomem_picomem2.pio: optional two-bit side-set,
IN_BASE=4 relative to GPIOBASE=16, eight OUT pins, no SET pins, left-shifting
IN/autopush20 and right-shifting OUT/autopull32, separate four-word FIFOs.

The instruction subset covers the assembled isa_bus program and its injected
WAIT instructions. Unsupported instructions fail explicitly. The caller owns
GPIO synchronization and mux propagation: pin_read() returns the inputs at
this clock edge, before this instruction's side-set changes the mux outputs.

Autopull timing follows RP2350 datasheet 11.5.4.2; MOV EXEC follows 11.5.7:
https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf
"""

from collections import deque


MASK32 = 0xFFFFFFFF


class Pio:
    def __init__(self, instructions, wrap_target=0, wrap=None, *, trace=False):
        self.instructions = tuple(int(word) for word in instructions)
        if not self.instructions or len(self.instructions) > 32:
            raise ValueError("PIO instruction memory requires 1..32 words")
        if any(word < 0 or word > 0xFFFF for word in self.instructions):
            raise ValueError("PIO instructions must be 16-bit words")
        self.wrap_target = wrap_target
        self.wrap = len(self.instructions) - 1 if wrap is None else wrap
        if not 0 <= self.wrap_target <= self.wrap < len(self.instructions):
            raise ValueError("Invalid PIO wrap range")
        self.tx = deque()
        self.rx = deque()
        self.pc = self.wrap_target
        self.x = 0
        self.y = 0
        self.osr = 0
        self.isr = 0
        self.out_count = 32  # SM_RESTART marks OSR empty and ISR empty.
        self.in_count = 0
        self.side = 3
        self.output_data = 0
        self.output_enable = 0  # Bit mask for the eight AD pins.
        self.cycles = 0
        self.stalled = None
        self.last_instruction = None
        self.trace = trace
        self.events = []
        self._delay = 0
        self._exec = None
        self._pending_push = False

    @property
    def total_cycles(self):
        return self.cycles

    @property
    def exec_stalled(self):
        return self._exec is not None and self.stalled is not None

    def _event(self, kind, value):
        if self.trace:
            self.events.append({"cycle": self.cycles, "pc": self.pc,
                                "kind": kind, "value": value})

    def _autopull(self):
        if self.out_count >= 32 and self.tx:
            self.osr = self.tx.popleft() & MASK32
            self.out_count = 0
            self._event("tx_pull", self.osr)

    def _push(self):
        self.rx.append(self.isr)
        self._event("rx_push", self.isr)
        self.isr = 0
        self.in_count = 0
        self._pending_push = False

    def _source(self, source, pins):
        if source == 0:
            # IN/MOV pin mapping rotates the 32-bit GPIO input bus.
            return ((pins >> 4) | (pins << 28)) & MASK32
        if source == 1:
            return self.x
        if source == 2:
            return self.y
        if source == 3:
            return 0
        if source == 6:
            return self.isr
        if source == 7:
            return self.osr
        raise NotImplementedError(f"Unsupported PIO source {source}")

    def tick(self, pin_read):
        """Advance one state-machine clock; return whether an instruction completed.

        FIFO appends/pops by the CPU must occur between calls. TX FIFO fullness
        and CPU writes to a full FIFO are handled by the caller's MMIO model.
        """
        self.cycles += 1
        pins = int(pin_read()) & MASK32
        self.stalled = None
        if self._delay:
            self._delay -= 1
            self.stalled = "delay"
            self._autopull()
            return False
        injected = self._exec is not None
        instruction = self._exec if injected else self.instructions[self.pc]
        self.last_instruction = instruction
        if instruction & 0x1000:
            side = (instruction >> 10) & 3
            if side != self.side:
                self.side = side
                self._event("side", side)
        delay = (instruction >> 8) & 3
        major = instruction >> 13
        arg1 = (instruction >> 5) & 7
        arg2 = instruction & 31
        next_pc = self.pc if injected else (
            self.wrap_target if self.pc == self.wrap else (self.pc + 1) & 31)
        next_exec = None

        if major == 0:  # JMP
            if arg1 == 0:
                take = True
            elif arg1 == 1:
                take = self.x == 0
            elif arg1 == 2:
                take = self.x != 0
                self.x = (self.x - 1) & MASK32
            elif arg1 == 3:
                take = self.y == 0
            elif arg1 == 4:
                take = self.y != 0
                self.y = (self.y - 1) & MASK32
            elif arg1 == 5:
                take = self.x != self.y
            elif arg1 == 6:
                take = bool(pins & 1)  # Default EXECCTRL_JMP_PIN=0.
            else:
                take = self.out_count < 32
            if take:
                next_pc = arg2
        elif major == 1:  # WAIT GPIO / PIN
            polarity = bool(arg1 & 4)
            source = arg1 & 3
            if source not in (0, 1):
                raise NotImplementedError("Only WAIT GPIO/PIN is configured")
            pin = arg2 if source == 0 else (arg2 + 4) & 31
            if bool(pins & (1 << pin)) != polarity:
                self.stalled = "wait"
        elif major == 2:  # IN, left shift, autopush threshold 20
            if not self._pending_push:
                count = arg2 or 32
                value = self._source(arg1, pins) & ((1 << count) - 1)
                self.isr = ((self.isr << count) | value) & MASK32
                self.in_count = min(32, self.in_count + count)
                self._pending_push = self.in_count >= 20
            if self._pending_push:
                if len(self.rx) >= 4:
                    self.stalled = "rx_full"
                else:
                    self._push()
        elif major == 3:  # OUT, right shift, autopull threshold 32
            if self.out_count >= 32:
                # Refilling an empty OSR cannot also shift it on this edge.
                self._autopull()
                self.stalled = "tx_pull" if self.out_count == 0 else "tx_empty"
            else:
                count = arg2 or 32
                value = self.osr & ((1 << count) - 1)
                self.osr >>= count
                self.out_count = min(32, self.out_count + count)
                if arg1 == 0:
                    self.output_data = value & 0xFF
                    self._event("output_data", self.output_data)
                elif arg1 == 1:
                    self.x = value
                elif arg1 == 2:
                    self.y = value
                elif arg1 == 3:
                    pass
                else:
                    raise NotImplementedError(f"Unsupported OUT destination {arg1}")
                self._autopull()
        elif major == 5:  # MOV, including RP2350 MOV PINDIRS
            value = self._source(arg2 & 7, pins)
            operation = arg2 >> 3
            if operation == 1:
                value ^= MASK32
            elif operation == 2:
                value = int(f"{value:032b}"[::-1], 2)
            elif operation == 3:
                raise NotImplementedError("Reserved MOV operation")
            if arg1 == 0:
                self.output_data = value & 0xFF
                self._event("output_data", self.output_data)
            elif arg1 == 1:
                self.x = value
            elif arg1 == 2:
                self.y = value
            elif arg1 == 3:
                self.output_enable = value & 0xFF
                self._event("output_enable", self.output_enable)
            elif arg1 == 4:
                next_exec = value & 0xFFFF
                delay = 0  # MOV EXEC's own delay bits are ignored.
            elif arg1 == 5:
                next_pc = value & 31
            elif arg1 == 6:
                self.isr = value
                self.in_count = 0
            elif arg1 == 7:
                self.osr = value
                self.out_count = 0
        elif major == 7:  # SET
            if arg1 in (0, 4):
                pass  # SET_COUNT=0 in the production state-machine config.
            elif arg1 == 1:
                self.x = arg2
            elif arg1 == 2:
                self.y = arg2
            else:
                raise NotImplementedError(f"Unsupported SET destination {arg1}")
        else:
            raise NotImplementedError(f"Unsupported PIO instruction 0x{instruction:04x}")

        if major != 3:
            self._autopull()
        if self.stalled:
            return False
        self.pc = next_pc
        self._exec = next_exec
        self._delay = delay
        return True
