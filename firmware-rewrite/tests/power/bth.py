"""Runs two parts of the owner's stock Bluetooth host image (nuttx_bth.bin 1.0.4.12): the driver of the motion sensor and
the thread that looks for a raised head. Unicorn executes the code; bus, clock and messages are answered here."""
import math
import struct

from unicorn import UC_ARCH_ARM, UC_HOOK_BLOCK, UC_MODE_MCLASS, UC_MODE_THUMB, Uc
from unicorn.arm_const import (UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_S0, UC_ARM_REG_SP,
                               UC_CPU_ARM_CORTEX_M33)

from harness import LOCAL
import armv81m                                          # harness.py says where it is

IMAGE = LOCAL / 'StrixOS-1.0.4.12/nuttx_bth.bin'
# (run address, offset in the file, length): what the start code of the image copies to RAM
COPIES = [(0x23000480, 0xa10, 14752), (0x23003e20, 0x43b0, 3488), (0x23005e40, 0x5150, 6944), (0x23007960, 0x6c70, 664),
          (0x2300f4e8, 0x11a4a0, 3448)]
STOP, TRANSFER, ANSWER = 0x60000100, 0x60000200, 0x60000300
DEVICE, BUS, OPERATIONS = 0x60010000, 0x60020000, 0x60021000


class Icm45608:
    """Registers of the motion sensor, also the inner ones behind 0x7c..0x7e. As a device of harness.I2c, too."""

    def __init__(self):
        self.registers, self.inner, self.changed = bytearray(256), {}, set()
        self.registers[0x72] = 0x81

    def write(self, register, data):
        for value in data:
            self[register] = value
            register += 1

    def __setitem__(self, register, value):
        registers = self.registers
        if register == 0x7f and value & 2:              # reset: everything to its first value, then "done" in 0x19
            self.__init__()
            self.registers[0x19] = 0x80
            return
        self.changed.add(register)
        if register == 0x7e:
            address = registers[0x7c] << 8 | registers[0x7d]
            self.inner[address] = value
            registers[0x7c], registers[0x7d] = address + 1 >> 8, address + 1 & 255
        else:
            registers[register] = value & 0x7f if register == 0x20 else value       # 0x20 bit 7: empty the FIFO, done at once

    def get(self, register, default=0):
        if register != 0x7e:
            return self.registers[register]
        address = self.registers[0x7c] << 8 | self.registers[0x7d]
        self.registers[0x7c], self.registers[0x7d] = address + 1 >> 8, address + 1 & 255
        return self.inner.get(address, 0)


class Lsm6dsr:
    """Registers of the other motion sensor."""

    def __init__(self):
        self.registers = bytearray(256)
        self.registers[0x0f], self.registers[0x12] = 0x6b, 0x04         # ID of an LSM6DSR; the stock does not ask for it

    def write(self, register, data):
        self.registers[register:register + len(data)] = data

    def __setitem__(self, register, value):
        self.registers[register] = value

    def get(self, register, default=0):
        return self.registers[register]


class Bth:
    met = []                                            # the 32-bit instructions of all these machines, for armv81m.left()

    def __init__(self, sensor=None):
        data = IMAGE.read_bytes()
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M33)
        for base in (0x0c000000, 0x2c000000, 0x28000000, 0x23000000, 0x03000000, 0x60000000):
            uc.mem_map(base, 0x200000)
        uc.mem_map(0xe0000000, 0x100000)
        for base in (0x0c000000, 0x2c000000, 0x28000000):
            uc.mem_write(base, data[:0x200000])
        for address, offset, count in COPIES:
            uc.mem_write(address, data[offset:offset + count])
            uc.mem_write(address - 0x20000000, data[offset:offset + count])     # the same memory, seen as code
        uc.mem_write(0xe000ed88, struct.pack('<I', 0xf00000))
        uc.hook_add(UC_HOOK_BLOCK, self._block)
        self.m55 = armv81m.install(uc, blocks=False)
        self.met.append(self.m55.met)
        self.data, self.us, self.log, self.sensor, self.heap = data, 0, [], sensor or Icm45608(), 0x60080000
        zero = lambda: self.answer(0)
        self.hooks = {TRANSFER: self._transfer, ANSWER: zero, 0x0c04a3ec: zero, 0x0c04b384: self._sleep, 0x0c04e048: self._sleep,
                      0x0c037158: zero, 0x0c037714: zero, 0x0c034274: self._clock, 0x0c0340fc: self._clock}

    def r(self, i):
        return self.uc.reg_read(UC_ARM_REG_R0 + i)

    def word(self, address):
        return struct.unpack('<I', bytes(self.uc.mem_read(address, 4)))[0]

    def put(self, address, *words):
        self.uc.mem_write(address, struct.pack(f'<{len(words)}I', *words))

    def answer(self, value):
        self.uc.reg_write(UC_ARM_REG_R0, value & 0xffffffff)
        self.uc.reg_write(UC_ARM_REG_PC, self.uc.reg_read(UC_ARM_REG_LR) | 1)

    def _block(self, uc, address, size, data):
        hook = self.hooks.get(address & ~1)
        if hook:
            hook()
        elif self.m55.look(address, size):
            uc.reg_write(UC_ARM_REG_PC, address | 1)    # the block again, as it is now

    def _sleep(self):
        self.us += self.r(0)
        self.answer(0)

    def _clock(self):                                   # struct timespec is the last argument in both
        to = self.r(1) if self.uc.reg_read(UC_ARM_REG_PC) & ~1 == 0x0c0340fc else self.r(0)
        self.uc.mem_write(to, struct.pack('<QI', self.us // 1000000, self.us % 1000000 * 1000))
        self.answer(0)

    def _transfer(self):                                # struct i2c_msg: frequency, address, flags, buffer, length
        messages = [struct.unpack('<IHHII', bytes(self.uc.mem_read(self.r(1) + 16 * i, 16))) for i in range(self.r(2))]
        frequency, address, _, buffer, count = messages[0]
        sent = bytes(self.uc.mem_read(buffer, count))
        if len(messages) == 2 and messages[1][2] & 1:
            got = bytes(self.sensor.get(sent[0] + i if sent[0] != 0x7e else 0x7e) for i in range(messages[1][4]))
            self.uc.mem_write(messages[1][3], got)
            self.log.append(('read', address, sent[0], got))
        else:
            sent += b''.join(bytes(self.uc.mem_read(m[3], m[4])) for m in messages[1:])
            self.sensor.write(sent[0], sent[1:])
            self.log.append(('write', address, sent[0], sent[1:]))
        self.answer(0)

    def call(self, function, *arguments, singles=()):
        for i, value in enumerate(arguments):
            self.uc.reg_write(UC_ARM_REG_R0 + i, value)
        for i, value in enumerate(singles):
            self.uc.reg_write(UC_ARM_REG_S0 + i, struct.unpack('<I', struct.pack('<f', value))[0])
        self.uc.reg_write(UC_ARM_REG_SP, 0x60100000)
        self.uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        self.uc.emu_start(function | 1, STOP)
        return self.r(0)

    def _bus(self):
        self.put(OPERATIONS, TRANSFER | 1, ANSWER | 1)
        self.put(BUS, OPERATIONS)

    def st_start(self):
        """The stock's lsm6dso32_register 0x0c097e84, then interval (26 Hz) and activate for both halves."""
        halves = []

        def allocate(size):
            def hook():
                count, self.heap = self.r(size), self.heap + (self.r(size) + 63 & ~31)
                self.uc.mem_write(self.heap - (count + 63 & ~31), bytes(count))
                self.answer(self.heap - (count + 63 & ~31))
            return hook
        self._bus()
        self.hooks.update({0x0c04b5f4: allocate(0), 0x0c0dda30: allocate(1)})
        for address in (0x0c04b598, 0x0c044870, 0x0c045134, 0x0c094594, 0x0c0448e4, 0x0c0449d4, 0x0c04e284):
            self.hooks[address] = lambda: self.answer(0)        # free, mutex and semaphore, interrupt
        self.hooks[0x0c038df8] = lambda: self.answer(5)         # kthread_create: a pid
        self.hooks[0x0c043cec] = lambda: (halves.append(self.r(0)), self.answer(0))         # sensor_register
        self.call(0x0c0985a4, BUS, 0)
        for half in halves:
            self.put(0x60070000, 1000000 // 26)
            self.call(0x0c096f10, half, 0, 0x60070000)
            self.call(0x0c097240, half, 0, 1)
        assert len(halves) == 2
        return self.sensor

    def icm_start(self):
        """The stock's init 0x0c09abe8 and start 0x0c09ae60 on the model; returns the model."""
        self._bus()
        device = bytearray(0x1580)
        device[0x70:0x78] = self.data[0x111f9c:0x111fa4]        # configuration table
        struct.pack_into('<IIB', device, 0x78, 50, BUS, 0x68)
        struct.pack_into('<IIII', device, 0x28, 0x0c09a20d, 0x0c09a3ed, 0, 0x0c09a3e9)
        self.uc.mem_write(DEVICE, bytes(device))
        self.put(0x23049314, DEVICE)
        assert self.call(0x0c09abe8, DEVICE) == 0 and self.call(0x0c09ae60, DEVICE) == 0
        return self.sensor

    def headup(self, mount, threshold, samples):
        """The stock thread 0x0c0c643c on [(acceleration, rate)], one every 200 ms. Returns [(ms, 0 nothing 1 up 2 down)]."""
        out, index = [], 0
        self.call(0x0c0c5a54, singles=[math.radians(x) for x in mount])
        self.uc.mem_write(0x23010138, struct.pack('<f', threshold))
        self.put(0x23010194, 5)                         # an open sensor
        self.put(0x2304b08c, 1)                         # "run"; not suspended, not paused:
        self.put(0x2304b0f4, 0)
        self.put(0x2304b0f8, 0)

        def newest():
            nonlocal index
            if index == len(samples):
                self.put(0x2304b08c, 0)
                return self.answer(0)
            acceleration, rate = samples[index]
            self.uc.mem_write(self.r(1), struct.pack('<Q8f', self.us, *acceleration, 25.0, *rate, 0.0))
            out.append([self.us // 1000, 0])
            index += 1
            self.answer(1)

        def send(kind, outstanding):
            def hook():
                out[-1][1] = kind
                self.put(0x2304a7a8, outstanding)
                self.answer(0)
            return hook
        self.hooks.update({0x0c04506c: lambda: self.answer(0), 0x0c035e1c: lambda: self.answer(0), 0x0c0c5b14: newest,
                           0x0c05f1e0: lambda: self.answer(0), 0x0c0c5bc8: lambda: self.answer(0),
                           0x0c0c5400: send(1, 1), 0x0c0c5520: send(2, 0)})
        self.us = 1000000
        self.call(0x0c0c643c)
        return [tuple(x) for x in out]
