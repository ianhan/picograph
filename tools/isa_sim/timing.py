"""Instruction timing estimate, not a cycle-accurate Cortex-M33 implementation.

Rules follow RP2350 datasheet sections 3.7.4.9.1-.12 (pp. 138-144):
https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf
Peripheral baseline costs: section 2.2.4-.6. Those measurements exclude other
cores, DMA and cache misses. Configurable memory surcharges are assumptions,
not measurements. No prefetcher, bus arbitration, store buffer or interrupts
are modeled. Memory/pin callbacks occur at the instruction boundary chosen by
the caller, not at a simulated internal pipeline stage.
"""
from collections import Counter


ALIASES = {"sb": "r9", "sl": "r10", "fp": "r11", "ip": "r12",
           "sp": "r13", "lr": "r14", "pc": "r15"}
BRANCHES = {"b", "bl", "blx", "bx", "cbz", "cbnz", "beq", "bne", "bhs",
            "bcs", "blo", "bcc", "bmi", "bpl", "bvs", "bvc", "bhi", "bls",
            "bge", "blt", "bgt", "ble", "bal"}
SHIFTS = {"lsl", "lsls", "lsr", "lsrs", "asr", "asrs", "ror", "rors", "rrx"}
MULTIPLIES = {"mul", "muls", "mla", "mls", "umull", "smull", "umlal", "smlal",
              "umaal", "smlabb", "smlabt", "smlatb", "smlatt", "smulbb", "smulbt",
              "smultb", "smultt", "smlad", "smladx", "smlsd", "smlsdx", "smuad",
              "smuadx", "smusd", "smusdx"}


def canonical(name):
    return ALIASES.get(name.lower(), name.lower())


class TimingModel:
    """Retain dependency/folding state across calls in actual execution order.

    ``pio_extra`` adds to the one-cycle AHB transfer baseline, independently
    of any following load-use delay. ``sram_extra`` is a per-access sensitivity
    parameter. Halfword-aligned branch targets conservatively count as 32-bit
    unless ``target_width(address)`` is supplied. APB defaults are its documented
    minimums; SRAM/SIO defaults exclude contention. Barrier costs are an explicit
    one-cycle assumption and cannot model waiting for concurrent observers.
    """
    def __init__(self, sram_extra=0, pio_extra=1, target_width=None):
        if not isinstance(sram_extra, int) or not isinstance(pio_extra, int) or min(sram_extra, pio_extra) < 0:
            raise ValueError("Memory surcharges must be nonnegative integer cycles")
        self.sram_extra = sram_extra
        self.pio_extra = pio_extra
        self.target_width = target_width
        self.cycles = 0
        self.instructions = 0
        self.totals = Counter()
        self.previous = None
        self.delayed = set()
        self.assumptions = {
            "cycle_accurate": False, "sram_extra": sram_extra,
            "pio_extra": pio_extra, "unaligned_branch_target": "decoded" if target_width else "assume_32bit",
            "barrier_cycles": 1, "mmio_effect_phase": "caller_instruction_boundary",
            "it_issue_cycles": 1, "exclusive_timing": "ordinary_load_store_assumption",
            "excluded": ["prefetch", "bus_arbitration", "other_core", "DMA", "interrupts", "cache_misses", "IT_folding"],
        }

    @staticmethod
    def _name(insn, register):
        return canonical(insn.reg_name(register))

    def _value(self, insn, operand, registers):
        if operand.type == 2:
            return operand.imm & 0xffffffff
        name = self._name(insn, operand.reg)
        values = {canonical(k): v for k, v in registers.items()}
        if name not in values:
            raise ValueError(f"Missing input register {name} for {insn.mnemonic}")
        return values[name] & 0xffffffff

    @staticmethod
    def _simple_immediate(value):
        value &= 0xffffffff
        low = value & 255
        second = (value >> 8) & 255
        return (value <= 255 or value == low * 0x01010101 or
                value == low * 0x00010001 or value == second * 0x01000100)

    def skipped(self, insn):
        """Account for one condition-failing IT slot, which Unicorn may omit.

        Its architectural outputs, dependencies and memory accesses do not
        occur. The datasheet assigns a failed slot one elapsed cycle.
        """
        previous = self.previous
        self.previous = {"address": insn.address, "size": insn.size,
                         "sequential": previous is not None and insn.address == previous["address"] + previous["size"],
                         "folded": False, "flags": False, "mnemonic": insn.mnemonic.lower().split(".")[0]}
        self.delayed = set()
        self.instructions += 1
        self.cycles += 1
        self.totals["failed_it_slot"] += 1
        return 1

    def cost(self, insn, registers_before, next_pc, memory_accesses):
        mnemonic = insn.mnemonic.lower().split(".")[0]
        operands = list(insn.operands)
        reads, writes = insn.regs_access()
        reads = {self._name(insn, r) for r in reads}
        writes = {self._name(insn, r) for r in writes}
        reg_operands = [self._name(insn, op.reg) for op in operands if op.type == 1]
        # Capstone 5.0.9 mislabels MRC destinations as reads and omits one
        # MCRR source. GPIO coprocessor transfers have explicit GPR operands.
        if mnemonic.startswith(("mrc", "mrrc")):
            reads, writes = set(), set(reg_operands)
        elif mnemonic.startswith(("mcr", "mcrr")):
            reads, writes = set(reg_operands), set()
        is_load = mnemonic.startswith(("ldr", "ldm", "lda")) or mnemonic == "pop"
        is_store = mnemonic.startswith(("str", "stm", "stl")) or mnemonic == "push"
        is_multiple = mnemonic.startswith(("ldm", "stm")) or mnemonic in ("push", "pop")
        load_pc = is_load and "r15" in writes
        branch = mnemonic in BRANCHES or "r15" in writes
        previous = self.previous
        sequential = previous is not None and insn.address == previous["address"] + previous["size"]
        if is_store:
            # Store data can forward; address generation cannot.
            reads = set()
            for op in operands:
                if op.type == 3:
                    for reg in (op.mem.base, op.mem.index):
                        if reg:
                            reads.add(self._name(insn, reg))
            if mnemonic == "push":
                reads.add("r13")
            elif mnemonic.startswith("stm") and reg_operands:
                reads.add(reg_operands[0])
        dependency = int(bool(reads & self.delayed))
        parts = Counter()
        if dependency:
            parts["result_dependency"] = dependency
        delayed = set()
        folded = False
        if is_multiple:
            count = len(reg_operands) - int(mnemonic.startswith(("ldm", "stm")))
            base = max(1, count)
        elif mnemonic.startswith(("ldrd", "strd")):
            base = 2
        else:
            base = 1

        if branch:
            taken = (next_pc & ~1) != insn.address + insn.size
            eligible = mnemonic not in ("bl", "blx", "cbz", "cbnz") and (
                mnemonic != "bx" or reg_operands == ["r14"])
            eligible = eligible and not load_pc and mnemonic != "mov"
            fold = bool(eligible and previous and previous["size"] == 2 and
                        (previous["sequential"] or previous["address"] % 4 == 0) and not previous["folded"])
            conditional = mnemonic not in ("b", "bal", "bl", "blx", "bx") and not load_pc
            known = not conditional or not (previous and previous["flags"])
            unaligned = False
            if taken and (next_pc & 2) and not (previous and previous["mnemonic"] in ("push", "pop")):
                unaligned = self.target_width is None or self.target_width(next_pc & ~1) == 4
            basic = base if load_pc else 0
            base = basic + (2 + int(load_pc) + int(unaligned) - int(known and fold) if taken else 1 - int(fold))
            folded = fold and (not taken or known)
            parts["branch"] += base
        elif mnemonic in ("udiv", "sdiv"):
            a, b = (self._value(insn, op, registers_before) for op in operands[-2:])
            if mnemonic == "sdiv":
                a = abs(a if a < 0x80000000 else a - 0x100000000)
                b = abs(b if b < 0x80000000 else b - 0x100000000)
            if not b:
                raise ValueError("Divide-by-zero timing is outside the documented model")
            n = a.bit_length() - b.bit_length()
            base = 2 if n < 0 else 4 + n // 4
            delayed = writes - {"cpsr", "apsr"}
            parts["divide"] += base
        elif mnemonic in MULTIPLIES:
            delayed = writes - {"cpsr", "apsr"}
            # Accumulator operands are consumed one cycle later than factors.
            if mnemonic in ("mla", "mls") and len(operands) == 4:
                factors = {self._name(insn, op.reg) for op in operands[1:3]}
                if not factors & self.delayed:
                    parts["result_dependency"] = 0
            parts["multiply"] += base
        elif is_load or is_store:
            if is_load:
                destinations = [r for r in reg_operands[int(mnemonic.startswith("ldm")):] if r in writes]
                if destinations and destinations[-1] != "r15":
                    delayed = {destinations[-1]} if is_multiple else writes - {"cpsr", "apsr", "r15"}
            parts["load" if is_load else "store"] += base
        elif mnemonic.startswith(("mrc", "mrrc", "mcr", "mcrr", "cdp")):
            if mnemonic.startswith(("mrc", "mrrc")):
                delayed = writes - {"cpsr", "apsr"}
            parts["coprocessor"] += base
        else:
            complex_op = mnemonic not in SHIFTS and mnemonic not in ("mov", "movs", "movw", "movt", "addw", "subw", "ubfx", "sbfx", "bfi") and any(
                (op.type == 1 and op.shift.type and not (op.shift.type == 2 and op.shift.value <= 3)) or
                (op.type == 2 and not self._simple_immediate(op.imm)) for op in operands)
            if complex_op or mnemonic == "sel":
                if insn.update_flags:
                    base += 1
                else:
                    delayed = writes - {"cpsr", "apsr"}
            if mnemonic == "nop" and insn.size == 2 and previous and previous["size"] == 2 and (
                    previous["sequential"] or previous["address"] % 4 == 0) and not previous["folded"]:
                base = 0
                folded = True
            parts["alu_or_control"] += base

        for access in memory_accesses:
            address = access["address"]
            beats = max(1, (access["size"] + 3) // 4)
            if 0x20000000 <= address < 0x20082000 or 0x21000000 <= address < 0x21080000:
                parts["sram_wait_assumption"] += self.sram_extra * beats
            elif 0x50200000 <= address < 0x50500000:
                parts["pio_wait_assumption"] += self.pio_extra * beats
            elif 0x40000000 <= address < 0x40200000:
                parts["apb_minimum_extra"] += (3 if access["write"] else 2) * beats
        cost = sum(parts.values())
        self.totals.update(parts)
        self.cycles += cost
        self.instructions += 1
        # A folded zero-cycle branch has not aged its predecessor's result.
        self.delayed = delayed | (self.delayed - writes if cost == 0 else set())
        self.previous = {"address": insn.address, "size": insn.size, "sequential": sequential,
                         "folded": folded, "flags": bool(insn.update_flags), "mnemonic": mnemonic}
        return cost
