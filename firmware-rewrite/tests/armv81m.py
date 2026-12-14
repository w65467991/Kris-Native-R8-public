#!/usr/bin/env python3
"""Lets Unicorn run code that was built for the Cortex-M55, as the stock's is and ours in an image.

Unicorn (2.1.4) has no core with Armv8.1-M. Most of its new instructions end a run there, but the 64-bit shifts (LSLL, LSRL, ASRL and the saturating and rounding
ones) look like an ORRS with the program counter or the stack pointer to a Cortex-M33 or M7, and it goes on with a wrong number. So does Capstone in a listing:
"orrs.w r3, r2, pc, lsr #16" is "lsrl r2, r3, #16".

  machine = armv81m.install(uc) once, after the model was chosen and before the first run: LSLL, LSRL, ASRL, UQSHLL, SQSHLL, URSHRL, SRSHRL, UQRSHLL, SQRSHRL,
                                their forms for one register, CSEL, CSINC, CSINV, CSNEG, DLS, WLS, LE. Anything else Unicorn does not know ends the run with
                                Unknown, which names it, MVE included. machine.ran: {address: how often} for the shifts.
  armv81m.left(machine.met)     what a disassembler reads differently for Armv8.1-M among all 32-bit instructions in the blocks that ran, and is not in the list
                                above. Has to be empty: it finds what nobody thought of. Without an argument: of all machines of this process.
  armv81m.py IMAGE BASE [END]   lists these instructions in a file that is loaded at BASE (needs llvm-objdump)

test_armv81m.py compares it with Renode, number by number."""

from collections import Counter
from functools import lru_cache
from pathlib import Path
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

from unicorn import UC_HOOK_BLOCK, UC_HOOK_INSN_INVALID, UC_HOOK_INTR
from unicorn import arm_const as arm

KNOWN = {'lsll', 'lsrl', 'asrl', 'uqshll', 'sqshll', 'urshrl', 'srshrl', 'uqrshll', 'sqrshrl', 'uqshl', 'sqshl', 'urshr', 'srshr', 'uqrshl', 'sqrshr',
         'csel', 'csinc', 'csinv', 'csneg', 'cset', 'csetm', 'cinc', 'cinv', 'cneg', 'dls', 'wls', 'le'}
UNDEFINED = b'\xf0\xf7\x00\xa0'                         # udf.w #0
REGISTERS = [getattr(arm, f'UC_ARM_REG_R{i}') for i in range(13)] + [arm.UC_ARM_REG_SP, arm.UC_ARM_REG_LR, arm.UC_ARM_REG_PC]
NOCP = 17
met = set()                                             # every 32-bit instruction in a block that ran on any machine here


class Unknown(RuntimeError):
    pass


def is_shift(first, second):
    """Not an ORRS: that one may not have the stack pointer or the program counter as its last operand. With bit 15 set and 15 at the end it is a CSEL."""
    return first & 0xfff0 == 0xea50 and (second & 15 == 13 or second & 0x800f == 15)


def signed(value, bits):
    return value - (1 << bits) if value >> bits - 1 & 1 else value


def shift(first, second, get):
    """Returns [(register, value), ...] and whether it saturated, or None."""
    low, high, kind, immediate = first & 14, second >> 8 & 15, second >> 4 & 15, (second >> 12 & 7) << 2 | second >> 6 & 3
    one, by_register = high == 15, second & 15 == 13    # one = the form for a single 32-bit register
    if not second & 0x100:
        return None
    if one:
        low, bits = first & 15, 32
        if first & 0xfff0 != 0xea50 or low in (13, 15):
            return None
        value = get(low)
    else:
        if high == 13:
            return None
        bits, value = 64, get(high) << 32 | get(low)
    special, least, most = bool(first & 1) or one, None, None
    if by_register:
        if second >> 12 in (13, 15) or kind & 0x5 or (kind & 8 and (one or not special)):
            return None                                 # kind: bit 3 saturates to 48 instead of 64 bits, bit 1 to the right
        amount, right = signed(get(second >> 12) & 255, 8), bool(kind & 2)
        if not special:
            result = signed(value, bits) if right else value
            amount = -amount if right else amount
            result = result << amount if amount >= 0 else result >> -amount
        else:                                           # UQRSHLL / UQRSHL to the left, SQRSHRL / SQRSHR to the right, both rounding and saturating
            number = signed(value, bits) if right else value
            amount = -amount if right else amount
            width = 48 if kind & 8 else bits
            if kind & 8 and amount <= -48:
                return None                             # Renode says 0 for a value that is wider than 48 bits, the description does not. The stock has none
            result = number << amount if amount >= 0 else number + (1 << -amount - 1) >> -amount
            least, most = (-(1 << width - 1), (1 << width - 1) - 1) if right else (0, (1 << width) - 1)
    else:
        kind, amount = kind & 3, immediate or 32
        if not special:
            if kind == 3:
                return None
            result = value << amount if kind == 0 else (value if kind == 1 else signed(value, 64)) >> amount
        elif kind == 0:                                 # UQSHLL, UQSHL
            result, least, most = value << amount, 0, (1 << bits) - 1
        elif kind == 3:                                 # SQSHLL, SQSHL
            result, least, most = signed(value, bits) << amount, -(1 << bits - 1), (1 << bits - 1) - 1
        else:                                           # URSHRL, URSHR; SRSHRL, SRSHR
            result = (value if kind == 1 else signed(value, bits)) + (1 << amount - 1) >> amount
    within = result if least is None else min(max(result, least), most)
    return [(low, within)] if one else [(low, within), (high, within >> 32)], within != result


def condition(code, flags):
    n, z, c, v = (flags >> i & 1 for i in (31, 30, 29, 28))
    true = [z, c, n, v, c and not z, n == v, n == v and not z, True][code >> 1]
    return bool(true) != bool(code & 1 and code != 15)


class Machine:
    def __init__(self, uc, other, blocks, interrupts):
        self.uc, self.other, self.seen, self.shifts, self.met, self.ran = uc, other, {}, {}, set(), Counter()
        if blocks:
            uc.hook_add(UC_HOOK_BLOCK, self._block)
        uc.hook_add(UC_HOOK_INSN_INVALID, self._invalid)
        if interrupts:
            uc.hook_add(UC_HOOK_INTR, self._interrupt)

    def get(self, i):
        return self.uc.reg_read(REGISTERS[i]) if i != 15 else 0

    def _block(self, uc, address, size, _):
        if self.look(address, size):
            uc.reg_write(arm.UC_ARM_REG_PC, address | 1)        # this block again, as it is now

    def look(self, address, size):
        """A block that is about to run. What the model would take for something else becomes an undefined instruction; true if there was one: the block has to be
        entered again. Only what runs is looked at, so data that looks like a shift stays as it is."""
        at = address & ~1
        code = bytes(self.uc.mem_read(at, size))
        if self.seen.get(at) == code:
            return False
        i, changed = 0, False
        while i + 4 <= size:
            first, second = struct.unpack_from('<HH', code, i)
            if first < 0xe800:
                i += 2
                continue
            if code[i:i + 4] != UNDEFINED or at + i not in self.shifts:
                self.met.add((first, second))
                met.add((first, second))
                if is_shift(first, second):
                    self.shifts[at + i] = first, second
                    self.uc.mem_write(at + i, UNDEFINED)
                    changed = True
            i += 4
        self.seen[at] = bytes(self.uc.mem_read(at, size))
        if changed:
            self.uc.ctl_remove_cache(at, at + size)
        return changed

    def _interrupt(self, uc, number, _):
        at = uc.reg_read(arm.UC_ARM_REG_PC) & ~1
        if number == NOCP:
            self._invalid(uc, _)
        else:
            raise Unknown(f'exception {number} at {at:#x}')

    def _invalid(self, uc, _):
        at = uc.reg_read(arm.UC_ARM_REG_PC) & ~1
        first, second = struct.unpack('<HH', uc.mem_read(at, 4))
        if at in self.shifts and (first, second) == struct.unpack('<HH', UNDEFINED):
            first, second = self.shifts[at]
            self.ran[at] += 1
        target, distance = at + 4, (second >> 1 & 0x3ff) << 2 | (second >> 11 & 1) << 1
        results, state = None, uc.reg_read(arm.UC_ARM_REG_XPSR)
        if is_shift(first, second):
            done = shift(first, second, self.get)
            if done:
                results = done[0]
                state |= done[1] << 27                  # Q
        elif first & 0xfff0 == 0xea50 and second >> 12 in (8, 9, 10, 11) and second >> 4 & 14 != 14 and first & 15 != 13 and second & 15 != 13 and second >> 8 & 15 not in (13, 15):
            other = self.get(second & 15)
            results = [(second >> 8 & 15, self.get(first & 15) if condition(second >> 4 & 15, state)
                        else (other, other + 1, ~other, -other)[second >> 12 & 3])]
        elif first & 0xfff0 == 0xf040 and second == 0xe001 and first & 15 not in (13, 15):                              # DLS
            results = [(14, self.get(first & 15))]
        elif first & 0xfff0 == 0xf040 and second & 0xf001 == 0xc001 and first & 15 not in (13, 15):                     # WLS
            count = self.get(first & 15)
            results = [(14, count)] if count else []
            target += 0 if count else distance
        elif first in (0xf00f, 0xf02f) and second & 0xf001 == 0xc001:                                                   # LE LR, label; LE label
            count = self.get(14)
            results = [(14, count - 1)] if first == 0xf00f and count > 1 else []
            target -= distance if first == 0xf02f or count > 1 else 0
        if results is None:
            if self.other and self.other(uc, at):
                return True
            error = Unknown(f'{first:04x} {second:04x} at {at:#x}: {name(first, second)}')
            if not hasattr(uc, '_hook_exception'):
                raise error                             # ends the run as well, but emu_start() only says "invalid instruction"
            uc._hook_exception = error
            uc.emu_stop()
            return True
        for register, value in results:
            uc.reg_write(REGISTERS[register], value & 0xffffffff)
        uc.reg_write(arm.UC_ARM_REG_PC, target | 1)
        it = state >> 8 & 0xfc | state >> 25 & 3        # in an IT block: on by one instruction, as the processor would have done it
        if it:
            it = it & 0xe0 | it << 1 & 0x1f if it & 7 else 0
        uc.reg_write(arm.UC_ARM_REG_XPSR, state & ~0x0600fc00 | (it & 0xfc) << 8 | (it & 3) << 25)
        return True


def install(uc, other=None, blocks=True, interrupts=True):
    """other(uc, address): for a machine that knows more instructions; true if it has done it, the program counter included. blocks=False: the caller has a hook
    for blocks that moves the program counter itself, and calls look() from there. interrupts=False: the caller handles processor exceptions itself."""
    return Machine(uc, other, blocks, interrupts)


# ---- with the disassembler -----------------------------------------------------------------------------------

def read(data, architecture, base=0):
    """{address: (number of bytes, text)}"""
    if not data:
        return {}
    triple, cpu = {'armv8.1-m.main': ('thumbv8.1m.main', 'cortex-m55'),
                   'armv8-m.main': ('thumbv8m.main', 'cortex-m33'),
                   'armv7e-m': ('thumbv7em', 'cortex-m7')}[architecture]
    llvm = os.environ.get('LLVM_OBJDUMP') or shutil.which('llvm-objdump') or '/opt/homebrew/opt/llvm/bin/llvm-objdump'
    names = b'\0.text\0.shstrtab\0'
    end = 52 + len(data) + len(names)
    sections = (end + 3) & ~3
    header = struct.pack('<16sHHIIIIIHHHHHH', b'\x7fELF\x01\x01\x01', 2, 40, 1, base | 1, 0, sections,
                         0x05000000, 52, 0, 0, 40, 3, 2)
    text = struct.pack('<10I', 1, 1, 6, base, 52, len(data), 0, 0, 2, 0)
    strings = struct.pack('<10I', 7, 3, 0, 0, 52 + len(data), len(names), 0, 0, 1, 0)
    with tempfile.NamedTemporaryFile(suffix='.elf') as file:
        file.write((header + data + names).ljust(sections, b'\0') + bytes(40) + text + strings)
        file.flush()
        out = subprocess.run([llvm, '-d', '-z', f'--triple={triple}-none-eabi', f'--mcpu={cpu}', file.name],
                             check=True, capture_output=True, text=True).stdout
    found = {}
    for line in out.splitlines():
        insn = re.match(r'^\s*([0-9a-f]+): ((?:[0-9a-f]{4} )+)\s+([^@]+)', line)
        if insn:
            address, raw, mnemonic = insn.groups()
            found[int(address, 16)] = 2 * len(raw.split()), ' '.join(mnemonic.split())
    return found


@lru_cache(maxsize=256)
def name(first, second):
    return read(struct.pack('<HH', first, second), 'armv8.1-m.main')[0][1]


def left(seen=None, model='armv8-m.main'):
    """model: what the machine's core is; armv7e-m for a Cortex-M7, whose machine then has to know LDA and STL itself.
    An instruction that the model's core itself refuses (Unicorn raises an invalid instruction on it, tried once in a core of its own) is not counted: had it
    run, the machine's hook for invalid instructions would have ended the run with Unknown, which names it. So the stock's MVE memcpy and memset (VDUP, WLSTP),
    which the suites replace by stubs at their entries, sit in blocks that ran without being taken for anything. What the model would run as another
    instruction stays in the list, and so does a coprocessor fault (NOCP), because a machine with its FPU on would run that one."""
    seen = sorted(met if seen is None else seen)
    data = b''.join(struct.pack('<HH', *pair) for pair in seen)
    old, new = ({at: (size, text.replace('CPSR', 'APSR')) for at, (size, text) in read(data, architecture).items()} for architecture in (model, 'armv8.1-m.main'))
    if any(set(texts) != set(range(0, len(data), 4)) for texts in (old, new)):
        raise RuntimeError('the disassembler splits the instructions differently')
    return [f'{first:04x} {second:04x} {new[4 * i][1]}' for i, (first, second) in enumerate(seen)
            if old[4 * i] != new[4 * i] and new[4 * i][1].split()[0] not in KNOWN and not refused(first, second, model)]


@lru_cache(maxsize=None)
def refused(first, second, model='armv8-m.main'):
    """True if the model's core raises an invalid instruction on these two halfwords (and not a coprocessor fault)."""
    from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB
    core = {'armv8-m.main': arm.UC_CPU_ARM_CORTEX_M33, 'armv7e-m': arm.UC_CPU_ARM_CORTEX_M7}[model]
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    uc.ctl_set_cpu_model(core)
    uc.mem_map(0, 0x10000)
    uc.mem_write(0x1000, struct.pack('<HH', first, second) + b'\x00\xbf' * 4)       # then NOPs
    uc.reg_write(arm.UC_ARM_REG_SP, 0x8000)
    invalid, exceptions = [], []
    uc.hook_add(UC_HOOK_INSN_INVALID, lambda uc, user: (invalid.append(1), False)[1])
    uc.hook_add(UC_HOOK_INTR, lambda uc, number, user: (exceptions.append(number), uc.emu_stop()))
    try:
        uc.emu_start(0x1001, 0x1004, count=1)
    except UcError:
        pass
    return bool(invalid) and not exceptions


def main():
    data, base = Path(sys.argv[1]).read_bytes(), int(sys.argv[2], 0)
    data = data[:int(sys.argv[3], 0) - base] if len(sys.argv) > 3 else data
    for address, (size, text) in sorted(read(data, 'armv8.1-m.main', base).items()):
        if size == 4 and is_shift(*struct.unpack_from('<HH', data, address - base)):
            print(f'{address:08x} {text}')


if __name__ == '__main__':
    main()
