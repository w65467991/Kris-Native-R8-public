"""Build bsp/boot.c, entry.S and boot_commit.c without NuttX and run them, or code of the stock AP, in Unicorn.

Every access to a device register is logged. This shows what our instructions do, not what the silicon does.
Needs arm-none-eabi-gcc, and from pip: unicorn, capstone, pyelftools.
"""

from collections import namedtuple
import json
from pathlib import Path
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn import (UC_HOOK_CODE, UC_HOOK_MEM_INVALID, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MEM_WRITE)
from unicorn import arm_const as arm

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path[:0] = [str(ROOT), str(ROOT / 'tests')]
import armv81m  # noqa: E402
import pack_ota  # noqa: E402

LOCAL = ROOT.parents[1] / '.local'              # the owner's stock files, not part of the project
STOCK_AP = pack_ota.STOCK / 'nuttx_ap.bin'
SYMBOLS = LOCAL / 'stock-symbols.json'
RETURN = 0x04020000                             # ROM: where a call comes back to
FAST, SLOW, RESET = 0x40000288, 0x40080050, 0x400800c8
PEND, RBK, IDLE, OTAV = 0x50454e44, 0x52424b21, 0xffffffff, 0x4f544156

Access = namedtuple('Access', 'kind address value size pc')


def compile_core(out, *defines, sources=('entry.S', 'boot.c', 'boot_commit.c'), cpu='cortex-m33'):
    """Our boot code with the firmware's own linker script and a stub for NuttX. Returns the ELF path."""
    out.mkdir(parents=True, exist_ok=True)
    (out / 'nuttx').mkdir(exist_ok=True)
    (out / 'nuttx/config.h').write_text('#define CONFIG_IDLETHREAD_STACKSIZE 4096\n')
    (out / 'errno.h').write_text('#define ENODEV 19\n#define EROFS 30\n#define EIO 5\n#define ENXIO 6\n#define ETIMEDOUT 110\n')
    flags = [f'-mcpu={cpu}', '-mthumb', '-mfloat-abi=soft', '-Os', '-ffreestanding', '-ffunction-sections', '-Wall', '-Wextra',
             '-Werror', f'-I{out}', f'-I{ROOT / "bsp"}', *('-D' + d for d in defines)]
    objects = []
    for source in [ROOT / 'bsp' / name for name in sources] + [HERE / 'stub.c']:
        objects.append(out / (source.stem + '.o'))
        subprocess.run(['arm-none-eabi-gcc', *flags, '-c', source, '-o', objects[-1]], check=True)
    script = ROOT / 'board/glasses/scripts/glasses.ld'
    subprocess.run(['arm-none-eabi-gcc', '-E', '-P', '-x', 'c', *flags, script, '-o', out / 'glasses.ld'], check=True)
    library = subprocess.run(['arm-none-eabi-gcc', *flags[:3], '-print-libgcc-file-name'], check=True, capture_output=True, text=True)
    elf = out / 'core.elf'
    subprocess.run(['arm-none-eabi-ld', '--no-undefined', '--fatal-warnings', '--no-warn-rwx-segments', '-T', out / 'glasses.ld', '-Map',
                    out / 'core.map', '-o', elf, *objects, library.stdout.strip()], check=True)
    return elf


def flat(elf):
    """The image as it goes into the package: load addresses from the start of the partition, end marker."""
    data = bytearray()
    with open(elf, 'rb') as stream:
        for segment in ELFFile(stream).iter_segments('PT_LOAD'):
            if segment['p_filesz']:
                at = segment['p_paddr'] - pack_ota.BASE
                data.extend(b'\0' * (at + segment['p_filesz'] - len(data)))
                data[at:at + segment['p_filesz']] = segment.data()
    data += bytes(-len(data) % 4) + struct.pack('<II', 0xbe57341d, 0x30190000)
    return bytes(data)


def symbols(elf):
    with open(elf, 'rb') as stream:
        return {s.name: s['st_value'] for s in ELFFile(stream).get_section_by_name('.symtab').iter_symbols()
                if s.name and s['st_shndx'] != 'SHN_UNDEF'}


class Nor:
    """Two SPI NOR chips behind the controller at 0x40190000, as far as an erase and a program need them.
    Written from the stock driver's order of accesses (docs/hw/boot.md); a step out of order raises."""

    def __init__(self, machine):
        self.machine, self.bits = machine, {0x04: 1 << 25 | 0xa0 << 4, 0x204: 1 << 19, 0x34: 0, 0x30: 0}
        self.sent, self.received, self.enabled, self.page, self.busy, self.log = bytearray(), [], False, None, 0, []
        self.broken = set()                                     # commands that the chips ignore

    def read(self, offset):
        if offset == 0x0c:
            return len(self.received) << 4 | (16 - len(self.sent) % 16 if self.page is None else 16) << 9
        if offset == 0x10:
            return self.received.pop(0)
        return self.bits.get(offset, 0)

    def write(self, offset, value, size):
        assert 0x40190001 in self.machine.regions.values(), 'the MPU has this controller read only'
        if offset == 0x08:
            assert size == 1, 'the FIFO takes bytes'
            self.sent.append(value)
            self.finish()
            return
        if offset == 0x18:
            if value & 2:
                self.sent.clear()
            if value & 1:
                self.received.clear()
            return
        if offset != 0:
            self.bits[offset] = value
            return
        assert self.bits[0x34] & 0x100, 'command while the memory window may still read'
        assert not self.bits[0x04] & 1 << 25, 'command in continuous read mode'
        command, address = value & 0xff, value >> 8
        twin = self.bits[0x204] >> 21 & 1
        if self.bits[0x04] & 1:                                 # extended command: read a register of both chips
            assert command == 5 and value >> 13 & 0x1ff == 2
            status = 0x11 if self.busy else 0
            self.busy = max(0, self.busy - 1)
            self.received = [0, status]
            return
        assert not self.busy, 'command while the chip is busy'
        if command == 0xeb:
            self.received = [0] * 4
        elif command == 0x06:
            self.enabled = True
        elif command == 0x20:
            assert self.enabled and twin and address % 0x2000 == 0
            self.log.append(('erase', address))
            if command not in self.broken:
                self.machine.uc.mem_write(0x30000000 + address, b'\xff' * 0x2000)
            self.enabled, self.busy = False, 3
        elif command == 0x02:
            assert self.enabled and address % 512 == 0 and self.bits[0x04] >> 12 & 0x1fff == 512 and not twin
            self.page = address
            self.finish()
        else:
            raise AssertionError(f'NOR command {command:#x}')

    def finish(self):
        if self.page is not None and len(self.sent) == 512:
            at = 0x30000000 + self.page
            old = self.machine.uc.mem_read(at, 512)
            if 0x02 not in self.broken:
                self.machine.uc.mem_write(at, bytes(a & b for a, b in zip(old, self.sent)))
            self.log.append(('program', self.page))
            self.sent.clear()
            self.page, self.enabled, self.busy = None, False, 2


class Machine:
    """Memory, a log of the registers and two clocks. `us` is the time; each read of a clock takes a microsecond."""

    SETCLR = {0x40000000 + o: 0x40000000 + (o & ~4) for p in (0, 8, 0x10, 0x18, 0x40, 0x48) for o in (p, p + 4)}

    def __init__(self, elf=None, slow_hz=16384):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_M33 if elf else arm.UC_CPU_ARM_CORTEX_M7)
        for base, size in ((0, 0x200000), (0x20000000, 0x400000), (0x10000000, 0x1000000), (0x30000000, 0x1000000), (0x18000000, 0x4000000),
                           (RETURN, 0x20000), (0xe0000000, 0x100000)):
            uc.mem_map(base, size)
        uc.mmio_map(0x40000000, 0x20000000, self._read, None, self._write, None)
        uc.hook_add(UC_HOOK_MEM_INVALID, self._invalid)
        self.m55 = armv81m.install(uc, interrupts=False)        # without a hook for exceptions Unicorn ends the run at one by itself
        uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, self._core, begin=0xe0000000, end=0xe00fffff)
        self.us, self.slow_hz, self.registers, self.log, self.end, self.after_reset = 0, slow_hz, {}, [], None, True
        self.memory_writes, self.nor, self.region, self.regions = [], Nor(self), 0, {}
        self.word(0xe000ed90, 16 << 8)                          # MPU_TYPE
        uc.mem_write(0x30188000, b'\xff' * 0x2000)
        self.symbols = {}
        if elf:
            self.symbols = symbols(elf)
            self.load(flat(elf))
        uc.mem_write(RETURN, b'\xfe\xe7')

    def load(self, image):
        self.uc.mem_write(0x10190000, image)
        self.uc.mem_write(0x30190000, image)
        for window in (0x10190000, 0x30190000):
            self.word(window, 0xbe57ec1c)                       # the installer's mark

    def flaky(self, readings):
        """Flash that reads differently each time, as a sector that was cut off in an erase: {address: [first, second, ...]}, the last one stays."""
        def read(uc, kind, address, size, value, _):
            if len(left.get(address, ())) > 0:
                uc.mem_write(address, struct.pack('<I', left[address].pop(0)))
        left = {address: list(values) for address, values in readings.items()}
        return self.uc.hook_add(UC_HOOK_MEM_READ, read, begin=min(left), end=max(left) + 3)

    def watch_memory(self):
        self.uc.hook_add(UC_HOOK_MEM_WRITE, lambda uc, kind, address, size, value, _: self.memory_writes.append((address, size)),
                         begin=0, end=0x3fffffff)

    def word(self, address, value=None):
        if value is None:
            return struct.unpack('<I', self.uc.mem_read(address, 4))[0]
        self.uc.mem_write(address, struct.pack('<I', value & 0xffffffff))

    # devices
    def _core(self, uc, kind, address, size, value, _):
        self.log.append(Access('w' if kind == UC_MEM_WRITE else 'r', address, value & 0xffffffff, size, uc.reg_read(arm.UC_ARM_REG_PC)))
        if kind == UC_MEM_WRITE and address == 0xe000ed98:
            self.region = value
        if kind == UC_MEM_WRITE and address == 0xe000ed9c:
            self.regions[self.region] = value

    def _read(self, uc, offset, size, _):
        address = 0x40000000 + offset
        if address in (FAST, FAST + 4):
            self.us += 1
            value = self.us * 6 >> (32 if address == FAST + 4 else 0) & 0xffffffff
        elif address == SLOW:
            self.us += 1
            value = self.us * self.slow_hz // 1000000 & 0xffffffff
        elif 0x40080100 <= address < 0x40080140 or 0x400000c0 <= address < 0x400000e0:
            value = 1                                           # hardware semaphore: ours
        elif 0x40190000 <= address < 0x40198000:
            value = self.nor.read(address - 0x40190000)
        else:
            value = self.registers.get(self.SETCLR.get(address & ~3, address & ~3), 0)
        value = value >> 8 * (address & 3) & (1 << 8 * size) - 1
        self.log.append(Access('r', address, value, size, uc.reg_read(arm.UC_ARM_REG_PC)))
        return value

    def _write(self, uc, offset, size, value, _):
        address = 0x40000000 + offset
        value &= (1 << 8 * size) - 1
        self.log.append(Access('w', address, value, size, uc.reg_read(arm.UC_ARM_REG_PC)))
        if 0x40190000 <= address < 0x40198000:
            self.nor.write(address - 0x40190000, value, size)
        elif address in self.SETCLR:
            name = self.SETCLR[address]
            old = self.registers.get(name, 0)
            self.registers[name] = old & ~value if address & 4 else old | value
        else:
            self.registers[address] = value
        if address == RESET and value & 0x4000:
            self.end = 'reset'
            uc.emu_stop()

    def _invalid(self, uc, kind, address, size, value, _):
        self.end = f'access to {address:#x} at {uc.reg_read(arm.UC_ARM_REG_PC):#x}'
        return False

    # running
    def call(self, function, *arguments, sp=0x202cff00, count=5000000):
        """Run until it returns or the chip is reset. Returns r0, or None after a reset."""
        address = self.symbols[function] if isinstance(function, str) else function
        for i, value in enumerate(arguments):
            self.uc.reg_write(arm.UC_ARM_REG_R0 + i, value & 0xffffffff)
        if sp:
            self.uc.reg_write(arm.UC_ARM_REG_SP, sp)
            self.uc.reg_write(arm.UC_ARM_REG_LR, RETURN | 1)
        self.end = None
        try:
            self.uc.emu_start(address | 1, RETURN, count=count)
        except (UcError, armv81m.Unknown) as error:
            raise AssertionError(f'{self.end or error} (pc {self.uc.reg_read(arm.UC_ARM_REG_PC):#x})') from error
        if self.end == 'reset':
            return None
        assert self.uc.reg_read(arm.UC_ARM_REG_PC) & ~1 == RETURN, f'still running at {self.uc.reg_read(arm.UC_ARM_REG_PC):#x}'
        return self.uc.reg_read(arm.UC_ARM_REG_R0)

    def writes(self, start=0x40000000, end=0x60000000):
        return [(a.address, a.value) for a in self.log if a.kind == 'w' and start <= a.address < end]


def stock_machine():
    """The stock AP 1.0.4.12 with its initialised RAM and ITCM in place. Needs the owner's files."""
    details, image, machine = json.loads(SYMBOLS.read_text()), STOCK_AP.read_bytes(), Machine()
    machine.load(image)
    for base, size in ((0x02500000, 0x10000), (0x21000000, 0x400000), (0x23000000, 0x400000), (0x23c00000, 0x20000)):
        machine.uc.mem_map(base, size)
    for start, end, offset in details['segments']:
        machine.uc.mem_write(start, image[offset:offset + end - start])
    for entry in details['entries']:
        machine.symbols.setdefault(entry['name'], entry['address'] & ~1)
    return machine
