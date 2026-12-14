#!/usr/bin/env python3
"""Host tests of the boot code: our real instructions in Unicorn, side by side with the stock's where there is one."""

import json
import struct
import subprocess
import unittest
import tempfile
from datetime import datetime, timedelta, timezone
from pathlib import Path

from capstone import Cs, CS_ARCH_ARM, CS_MODE_MCLASS, CS_MODE_THUMB, CS_MODE_V8

from common import (FAST, IDLE, OTAV, PEND, RBK, RESET, ROOT, SLOW, STOCK_AP, SYMBOLS, Machine, arm, armv81m, compile_core, flat, pack_ota, stock_machine,
                    symbols)

WDT = 0x40082000
RECORD = 0x202e0000
RECORD_SIZE = None
UI, INPUT, LINK = 0, 1, 2
REASON = {'ran': 0, 'restart': 1, 'trial': 2, 'watchdog': 3, 'fault': 4, 'panic': 5, 'recovery': 6, 'rollback': 7}
FIELD = {name: 4 * i for i, name in enumerate(
    'magic version boots build stage reason entry_slow end_slow seen feeds entry_sp entry_control entry_vtor entry_ccr entry_mode '
    'entry_gate entry_cpuid entry_mpu flag_magic flag_state flag_attempts tcm0 tcm1 tcm2 tcm3 counters mpu_missing ipsr exc_return sp'.split())}
FIELD.update(rescues=0x12c, rescue_result=0x130, stuck=0x134, notes=0x138, pins=0x148, pending=0x154, analog=0x158, analog_stage=0x15c, analog_intact=0x160, analog_entry=0x174,
             analog_skipped=0x250, analog_counters=0x254, memory_checks=0x25c, memory_wrong=0x260, memory_at=0x264)
PANEL, PANEL_MODE = (0x40081234, 0xd15), 0x202c0000             # stub.c
ADOP = 0x41444f50
ANALOG = 0x202c0010                     # stub.c: the error analog_boot() ends with, whether everything is as before, how often it was called
ROUNDS, STARTS = 0x100, 0x104           # in the validation block: our counts of requests and of starts on a trial that nobody else counts, one more zero for each
FEED = [(WDT + 0xc00, 0x1acce551), (WDT, 8000 * 16384 // 1000 - 1), (WDT + 0xc00, 1)]


def setUpModule():
    global FOLDER, TRIAL, COMMIT, STOCK
    FOLDER = tempfile.TemporaryDirectory()
    TRIAL = compile_core(Path(FOLDER.name) / 'trial', 'BUILD_SOURCE=' + 'a' * 40, 'BUILD_NUMBER=201')
    COMMIT = compile_core(Path(FOLDER.name) / 'commit', 'BOOT_ALLOW_CONFIRM=1', 'BOOT_ALLOW_RECOVERY=1', 'STORAGE_WRITES=1', 'CHARGE_WRITES=1',
                          'POWER_OFF=1')
    STOCK = STOCK_AP.is_file() and SYMBOLS.is_file()


def tearDownModule():
    FOLDER.cleanup()
    unknown = armv81m.left()
    if unknown:
        raise AssertionError(f'Unicorn may have run these as something else: {unknown}')


def booted(elf=None, state=PEND, attempts=1, **options):
    """Run the image from the second stage's jump to nx_start."""
    machine = Machine(elf or TRIAL, **options)
    on_trial(machine, state, attempts)
    restart(machine)
    return machine


def on_trial(machine, state=PEND, attempts=1):
    machine.word(0x30188020, OTAV)
    machine.word(0x30188024, state)
    machine.word(0x30188038, attempts)


def restart(machine):
    machine.uc.reg_write(arm.UC_ARM_REG_SP, 0x202fffe0)
    machine.word(0xe000ed08, 0x04020000)
    machine.call('rayneo_ap_start', sp=None)


def field(machine, name, record=RECORD):
    return machine.word(record + FIELD[name])


class Analog(unittest.TestCase):
    """boot.c around analog.c, for which stub.c stands."""
    def end(self, machine, error, intact):
        machine.word(ANALOG, error)
        machine.word(ANALOG + 4, intact)
        restart(machine)
        return machine

    def said(self, machine, word):
        """The last line in the log about it has this word behind it."""
        log = bytes(machine.uc.mem_read(0x202e2008, machine.word(0x202e2004)))
        self.assertEqual(log.rsplit(b'R8-BOOT: analog ', 1)[1].split(b' ')[0].rstrip(b','), word)

    def test_good(self):
        machine = booted()
        self.said(machine, b'stock')
        self.assertEqual([field(machine, name) for name in ('analog', 'analog_stage', 'analog_entry', 'analog_skipped', 'stage')], [0, 4, 0x08002c16, 0, 3])
        self.assertEqual((machine.end, machine.word(ANALOG + 8), field(machine, 'analog_counters')), (None, 1, field(machine, 'counters')))
        machine = booted(COMMIT, state=IDLE)
        self.assertEqual((machine.end, machine.word(ANALOG + 8)), (None, 1))

    def test_behind_the_guard(self):
        """Not before a request for the rollback, but in an image that stays up stuck: it needs its radio."""
        machine = booted(state=IDLE)
        for _ in range(2):
            self.assertEqual((machine.end, machine.word(ANALOG + 8)), ('reset', 0))
            restart(machine)
        restart(machine)
        self.assertEqual((machine.end, machine.call('boot_stuck'), machine.word(ANALOG + 8)), (None, 1, 1))

    def test_as_before(self):
        """It gave up and everything is as the second stage left it: the image goes on. The next start of the same image does not try again and keeps the details."""
        machine = self.end(booted(), 5, 1)
        self.assertEqual((machine.end, field(machine, 'analog'), field(machine, 'stage'), machine.word(ANALOG + 8)), (None, 0xfffffffb, 3, 2))
        self.said(machine, b'undone')
        for skipped in (1, 2):
            self.end(machine, 0, 0)
            self.said(machine, b'skipped')
            self.assertEqual((machine.end, field(machine, 'stage'), machine.word(ANALOG + 8)), (None, 3, 2))
            self.assertEqual([field(machine, name) for name in ('analog', 'analog_stage', 'analog_intact', 'analog_entry', 'analog_skipped')], [0xfffffffb, 4, 1, 0x08002c16, skipped])
        machine.word(RECORD + FIELD['build'], 0)                # another image was installed
        self.end(machine, 0, 0)
        self.assertEqual((machine.end, field(machine, 'analog'), field(machine, 'analog_skipped'), machine.word(ANALOG + 8)), (None, 0, 0, 3))

    def test_psram_is_gone(self):
        """A reset, which on trial brings the old firmware back. Whoever starts again leaves it out; so does one that hung in it."""
        machine = self.end(booted(), 5, 0)
        self.assertEqual((machine.end, field(machine, 'reason'), field(machine, 'stage'), machine.registers[0x40080038], machine.nor.log), ('reset', REASON['panic'], 2, 0x10000, []))
        self.assertIn(b'PSRAM has not come back', bytes(machine.uc.mem_read(RECORD, 0x200)))
        self.said(machine, b'broken')
        self.end(machine, 5, 0)
        self.assertEqual((machine.end, field(machine, 'analog'), field(machine, 'analog_skipped'), field(machine, 'stage')), (None, 0xfffffffb, 1, 3))
        machine = booted()
        machine.word(RECORD + FIELD['analog'], 1)               # ANALOG_RUNNING: the watchdog ended it in there
        restart(machine)
        self.assertEqual((machine.end, field(machine, 'analog'), field(machine, 'analog_skipped'), machine.word(ANALOG + 8)), (None, 1, 1, 1))

    def test_check_while_it_runs(self):
        """PSRAM that has become bad ends a trial, and a run of an image that stays, if it had the set-up: the next one leaves it out and then only counts."""
        machine = booted()
        for count in (1, 2):
            machine.call('boot_memory_check')
            self.assertEqual((machine.end, field(machine, 'memory_checks'), field(machine, 'memory_wrong')), (None, count, 0))
        machine.word(ANALOG + 12, 5)
        machine.call('boot_memory_check')
        self.assertEqual([field(machine, name) for name in ('reason', 'analog', 'memory_checks', 'memory_wrong', 'memory_at')], [REASON['panic'], 0xfffffff5, 3, 5, 0x3a123455])
        self.assertEqual((machine.end, machine.registers[0x40080038], machine.nor.log), ('reset', 0x10000, []))
        self.assertIn(b'PSRAM does not keep its content', bytes(machine.uc.mem_read(RECORD, 0x200)))

        machine = booted(COMMIT, state=IDLE)
        machine.word(ANALOG + 12, 5)
        machine.call('boot_memory_check')
        self.assertEqual(machine.end, 'reset')
        restart(machine)
        self.assertEqual((machine.end, field(machine, 'analog'), field(machine, 'analog_skipped'), machine.word(ANALOG + 8)), (None, 0xfffffff5, 1, 1))
        for count in (1, 2):
            machine.call('boot_memory_check')
            self.assertEqual((machine.end, field(machine, 'memory_checks'), field(machine, 'memory_wrong'), field(machine, 'reason')), (None, count, 5 * count, 0))

    def test_check_in_a_stuck_image(self):
        machine = booted(state=IDLE)
        for _ in range(3):
            restart(machine)
        self.assertEqual((machine.end, machine.call('boot_stuck')), (None, 1))
        machine.word(ANALOG + 12, 5)
        machine.call('boot_memory_check')
        self.assertEqual((machine.end, field(machine, 'memory_wrong'), field(machine, 'analog')), (None, 5, 0))

    def test_left_out(self):
        elf = compile_core(Path(FOLDER.name) / 'no-analog', 'BOOT_ANALOG=0', 'BUILD_SOURCE=' + 'a' * 40)
        self.assertNotIn('analog_boot', symbols(elf))
        self.assertEqual(booted(elf).end, None)
        self.assertIn(b'\nANALOG=3\n', flat(TRIAL))
        for image in (flat(elf), *(flat(TRIAL).replace(b'\nANALOG=3\n', old) for old in (b'\nANALOG_3\n', b'\nANALOG=1\n', b'\nANALOG=2\n'))):     # without the line, the calibration, the start
            with self.assertRaisesRegex(pack_ota.ImageError, '--allow no-analog$'):
                pack_ota.pack(image, pack_ota.STOCK, Path(FOLDER.name) / 'no.zip')


class Start(unittest.TestCase):
    def test_header_is_what_the_loaders_want(self):
        for elf, profile in ((TRIAL, 'TRIAL 300S'), (COMMIT, '+NAND-WRITES+CONFIRM+RECOVERY+CHARGE-WRITES+POWER-OFF')):
            self.assertEqual(pack_ota.check_image(flat(elf))['PROFILE'], profile)

    def test_order_of_the_first_instructions(self):
        """Nothing but registers before the watchdog runs; then VTOR; then the stack; only then memory."""
        machine, steps = Machine(TRIAL), []
        on_trial(machine)
        from unicorn import UC_HOOK_CODE
        machine.watch_memory()
        machine.uc.hook_add(UC_HOOK_CODE, lambda uc, address, size, _: steps.append((address, len(machine.log), len(machine.memory_writes))))
        restart(machine)
        devices = [a for a in machine.log if a.kind == 'w']
        self.assertEqual([(a.address, a.value) for a in devices[:12]],
                         [(0x40000194, 0xc), (WDT + 0xc00, 0x1acce551), (WDT, FEED[1][1]), (WDT + 0xc, 1), (WDT + 8, 3), (WDT + 0xc00, 1),
                          (0xe000ed08, machine.symbols['_vectors']), (0xe000ed18, 0), (0xe000ed24, 0x70000),
                          (0x4008900c, 0x800), (0x40089004, 0x800), (0x40086018, 0)])                   # pixel supply off
        started = next(i for i, (_, log, _) in enumerate(steps) if any(a.address == WDT + 8 for a in machine.log[:log]))
        vectors = next(i for i, (_, log, _) in enumerate(steps) if any(a.address == 0xe000ed08 and a.kind == 'w' for a in machine.log[:log]))
        self.assertLessEqual(started, 16)
        self.assertLessEqual(vectors, 22)
        self.assertEqual(steps[vectors][2], 0, 'memory was written before our vectors were in place')
        self.assertEqual(machine.symbols['_vectors'] % 1024, 0)

    def test_writes_nothing_that_is_not_ours(self):
        machine = Machine(TRIAL)
        machine.watch_memory()
        on_trial(machine)
        restart(machine)
        ours = [(0x202e0000, 0x202e6000), (machine.symbols['_sdata'], machine.symbols['_boot_stack_top']),
                (machine.symbols['_sitcm'], machine.symbols['_eitcm']), (ANALOG, ANALOG + 16)]
        for address, size in machine.memory_writes:
            self.assertTrue(any(low <= address and address + size <= high for low, high in ours), hex(address))
        allowed = {0x40000194, 0x40000010, 0x40000008, 0x40000048, 0x40000040,         # watchdog and UART clocks
                   0x4008900c, 0x40089004, 0x40086018}                                  # pixel supply
        for address, _ in machine.writes():
            self.assertTrue(address in allowed or WDT <= address < WDT + 0x1000 or 0x4000b000 <= address < 0x4000c000, hex(address))

    def test_pixel_supply(self):
        """Off in the first instructions; the record has the three registers as the reset left them."""
        machine = Machine(TRIAL)
        on_trial(machine)
        for address, value in ((0x40089000, 0x2c00), (0x40089004, 0x3800), (0x40086018, 0x12345678)):
            machine.registers[address] = value
        restart(machine)
        self.assertEqual([machine.word(RECORD + FIELD['pins'] + 4 * i) for i in range(3)], [0x2c00, 0x3800, 0x12345678])
        self.assertEqual(machine.writes(0x40086000, 0x4008a000),
                         [(0x4008900c, 0x800), (0x40089004, 0x800), (0x40086018, 0x12340678)])
        self.assertIn(b'pins 00002c00 00003800 12345678', bytes(machine.uc.mem_read(0x202e2000, 0x1000)))

    def test_data_and_bss(self):
        machine = Machine(TRIAL)
        on_trial(machine)
        machine.word(machine.symbols['bss_test'], 99)
        restart(machine)
        self.assertEqual(machine.word(machine.symbols['data_test']), 0x12345678)
        self.assertEqual(machine.word(machine.symbols['bss_test']), 0)

    def test_survives_a_stopped_slow_clock(self):
        machine = booted(slow_hz=0)
        self.assertEqual(field(machine, 'stage'), 3)

    def test_record_of_the_entry(self):
        machine = booted()
        self.assertEqual(field(machine, 'magic'), 0x52384252)
        self.assertEqual(field(machine, 'entry_sp'), 0x202fffe0)
        self.assertEqual(field(machine, 'entry_vtor'), 0x04020000)
        self.assertEqual(field(machine, 'flag_state'), PEND)
        self.assertEqual(field(machine, 'flag_attempts'), 1)
        self.assertEqual(field(machine, 'mpu_missing'), 0)
        self.assertAlmostEqual(field(machine, 'counters'), 6e6 * 32 / 16384, delta=400)

    def test_mpu_regions_are_disjoint_and_the_flash_controllers_read_only(self):
        for elf in (TRIAL, COMMIT):
            machine, regions, number = booted(elf), {}, None
            for access in machine.log:
                if access.kind == 'w' and access.address == 0xe000ed98:
                    number = access.value
                if access.kind == 'w' and access.address == 0xe000ed9c:
                    regions[number] = [access.value]
                if access.kind == 'w' and access.address == 0xe000eda0 and access.value & 1:
                    regions[number].append(access.value)
            spans = sorted((base & ~31, limit | 31, base & 6) for base, limit in regions.values())
            for one, two in zip(spans, spans[1:]):
                self.assertLess(one[1], two[0])
            for controller in (0x40190000, 0x50140000):
                covered = [access for low, high, access in spans if low <= controller and high >= controller + 0x7fff]
                self.assertEqual(covered, [4])                                          # 4: read only
            self.assertFalse(any(low <= 0x40198000 <= high for low, high, _ in spans))   # the NAND's is left alone
            control = [a.value for a in machine.log if a.kind == 'w' and a.address == 0xe000ed94]
            self.assertEqual(control[-1], 5)


class Health(unittest.TestCase):
    def feeds(self, machine, *calls):
        machine.log.clear()
        for function, *arguments in calls:
            machine.call(function, *arguments)
        writes = machine.writes(WDT, WDT + 0x1000)
        self.assertEqual(len(writes) % 3, 0)
        for i in range(0, len(writes), 3):
            self.assertEqual(writes[i:i + 3], FEED)
        return len(writes) // 3

    def test_every_part_must_have_checked_in(self):
        machine = booted()
        alive = [('boot_alive', p) for p in (UI, INPUT, LINK)]
        self.assertEqual(self.feeds(machine, *alive[:2] * 50), 0)
        self.assertEqual(self.feeds(machine, alive[2]), 1)
        self.assertEqual(self.feeds(machine, alive[2], alive[0], alive[2]), 0)          # the count starts again after a feed
        self.assertEqual(self.feeds(machine, alive[1]), 1)
        for missing in range(3):
            self.feeds(machine, *alive)
            self.assertEqual(self.feeds(machine, *[a for a in alive if a[1] != missing] * 20), 0)
            self.feeds(machine, alive[missing])
        self.assertEqual(self.feeds(machine, *[('boot_alive', p) for p in (3, 7, 31, 32, 99)] * 3), 0)

    def test_time_alone_and_the_tick_feed_nothing(self):
        machine = booted()
        self.assertEqual(self.feeds(machine, *[('boot_tick',)] * 100, ('boot_time_us',), ('boot_write', machine.symbols['boot_build_text'])), 0)

    def test_stages_go_forward_only(self):
        machine = booted()
        self.assertEqual(field(machine, 'stage'), 3)
        self.assertEqual(self.feeds(machine, ('boot_stage', 4), ('boot_stage', 4), ('boot_stage', 2)), 1)
        self.assertEqual(self.feeds(machine, ('boot_stage', 99)), 0)
        self.assertEqual(field(machine, 'stage'), 4)

    def test_trial_ends_by_either_clock(self):
        for hertz, seconds in ((16384, 300), (16000, 300), (0, 300), (32768, 150)):
            machine = booted(slow_hz=hertz)
            start = machine.us
            machine.us = int((seconds - 1) * 1e6)
            self.feeds(machine, *[('boot_alive', p) for p in (0, 1, 2)], ('boot_tick',))
            self.assertIsNone(machine.end, hertz)
            machine.us = int((seconds + 1) * 1e6) + start
            for function in (('boot_tick',), ('boot_alive', UI)):
                machine.word(RECORD + FIELD['reason'], 0)
                machine.call(*function)
                self.assertEqual(machine.end, 'reset', hertz)
                self.assertEqual(field(machine, 'reason'), REASON['trial'])

    def test_no_feed_after_the_end_of_a_trial(self):
        machine = booted()
        machine.us = int(301e6)
        machine.log.clear()
        machine.call('boot_stage', 5)
        self.assertEqual(machine.writes(WDT, WDT + 0x1000), [])

    def test_commit_image_runs_on(self):
        machine = booted(COMMIT, state=IDLE)
        machine.us = int(4000e6)
        self.assertEqual(self.feeds(machine, *[('boot_alive', p) for p in (0, 1, 2)], ('boot_tick',)), 1)
        self.assertEqual(machine.call('boot_trial_left'), 0)


class End(unittest.TestCase):
    def test_reset_is_the_stocks(self):
        if not STOCK:
            self.skipTest('no stock files')
        ours, theirs = booted(), stock_machine()
        at = len(ours.writes())
        ours.call('boot_reset', REASON['restart'])
        self.assertEqual(ours.end, 'reset')
        theirs.call('hal_cmu_reset_set', 0xd8)
        self.assertEqual(theirs.end, 'reset')
        tail = [w for w in ours.writes()[at:] if not (0x4000b000 <= w[0] < 0x4000c000 or WDT <= w[0] < WDT + 0x1000 or w[0] == 0x40080038)]
        self.assertEqual(tail.pop(0), PANEL)
        self.assertEqual(tail, theirs.writes())
        self.assertEqual(tail[-1], (RESET, 0x4000))
        self.assertIn((0x40080038, 0x10000), ours.writes())
        self.assertEqual(ours.word(0x20100400), 0)

    def test_second_record(self):
        machine = booted()
        machine.call('boot_stage', 5)
        machine.call('boot_reset', REASON['restart'])
        restart(machine)
        last = machine.call('boot_last')
        self.assertEqual(field(machine, 'reason', last), REASON['restart'])
        self.assertEqual(field(machine, 'stage', last), 5)
        self.assertEqual((field(machine, 'boots', last), field(machine, 'boots')), (1, 2))
        self.assertEqual(field(machine, 'reason'), REASON['ran'])

    def test_first_boot_after_a_cold_start_has_no_last_run(self):
        machine = Machine(TRIAL)
        on_trial(machine)
        machine.uc.mem_write(RECORD, b'\xa5' * 0x6000)
        restart(machine)
        self.assertEqual(machine.call('boot_last'), 0)
        self.assertEqual(field(machine, 'boots'), 1)

    def test_fault_path(self):
        machine = booted()
        frame = 0x20200000
        machine.uc.mem_write(frame, struct.pack('<8I', 1, 2, 3, 4, 12, 0x1019aaaa, 0x1019bbbb, 0x01000000))
        machine.uc.reg_write(arm.UC_ARM_REG_PSP, frame)
        machine.uc.reg_write(arm.UC_ARM_REG_R4, 0x44444444)
        machine.uc.reg_write(arm.UC_ARM_REG_LR, 0xfffffffd)
        machine.word(0xe000ed28, 0x8200)
        machine.call('boot_exception', sp=None)
        self.assertEqual(machine.end, 'reset')
        self.assertEqual(field(machine, 'reason'), REASON['fault'])
        self.assertEqual(machine.word(RECORD + FIELD['sp'] + 4 + 24), 0x1019bbbb)
        self.assertEqual(machine.word(RECORD + 0x98), 0x44444444)
        self.assertTrue(machine.word(0xe000ed14) & 0x100)       # BFHFNMIGN: in a HardFault, bus errors of the panel's blocks do no harm
        # one more while the first is being handled: straight to the reset. That the core comes here a second time at all is not shown
        # here (Unicorn knows no lockup), but by emulate.py fault-in-fault
        machine.log.clear()
        machine.uc.reg_write(arm.UC_ARM_REG_LR, 0xfffffff1)
        machine.call('boot_exception', sp=None)
        self.assertEqual(machine.end, 'reset')
        self.assertEqual(machine.writes(0x4000b000, 0x4000c000), [])

    def test_panic(self):
        machine = booted()
        machine.uc.mem_write(0x20200000, b'file.c\0')
        machine.uc.mem_write(0x20200100, b'x' * 200 + b'\0')
        machine.call('boot_panic', 0x20200000, 77, 0x20200100, 0x10191235)
        self.assertEqual(machine.end, 'reset')
        self.assertEqual(field(machine, 'reason'), REASON['panic'])

    def test_panel_off_before_every_reset(self):
        def fault(machine):
            machine.uc.reg_write(arm.UC_ARM_REG_PSP, 0x20200000)
            machine.uc.reg_write(arm.UC_ARM_REG_LR, 0xfffffffd)
            machine.call('boot_exception', sp=None)

        def trial_end(machine):
            machine.us = int(301e6)
            machine.call('boot_tick')
        ways = {'restart': lambda m: m.call('boot_reset', REASON['restart']), 'fault': fault, 'trial': trial_end,
                'panic': lambda m: m.call('boot_panic', 0, 0, 0, 0), 'recovery': lambda m: m.call('boot_enter_installer')}
        for reason, way in ways.items():
            machine = booted(COMMIT if reason == 'recovery' else TRIAL)
            machine.log.clear()
            way(machine)
            self.assertEqual((machine.end, field(machine, 'reason')), ('reset', REASON[reason]), reason)
            writes = [w for w in machine.writes() if not 0x4000b000 <= w[0] < 0x4000c000]
            self.assertEqual(writes[:4], [FEED[0], (WDT, 16384 // 4), FEED[2], PANEL], reason)

    def test_a_panel_that_fails_does_not_stop_a_reset(self):
        machine = booted()                                      # a fault in it: the next exception goes straight to the reset
        machine.word(PANEL_MODE, 1)
        with self.assertRaises(AssertionError):
            machine.call('boot_reset', REASON['restart'])
        machine.log.clear()
        machine.uc.reg_write(arm.UC_ARM_REG_LR, 0xfffffff1)
        machine.call('boot_exception', sp=None)
        self.assertEqual((machine.end, field(machine, 'reason')), ('reset', REASON['restart']))
        self.assertNotIn(PANEL, machine.writes())
        machine = booted()                                      # a hang: the watchdog has 1/4 s
        machine.word(PANEL_MODE, 2)
        with self.assertRaisesRegex(AssertionError, 'still running'):
            machine.call('boot_reset', REASON['restart'], count=200000)
        self.assertEqual([v for a, v in machine.writes() if a == WDT][-1], 16384 // 4)

    def test_no_display_in_the_build(self):
        elf = compile_core(Path(FOLDER.name) / 'dark', 'NO_DISPLAY')
        self.assertFalse(symbols(elf).get('display_emergency_off'))
        machine = booted(elf)
        machine.call('boot_reset', REASON['restart'])
        self.assertEqual(machine.end, 'reset')

    def test_remap_word(self):
        """0x401900B0 is read at the entry, nothing else: does the second stage ever hand over with the NOR remap on?"""
        machine = booted()
        self.assertEqual(machine.word(RECORD + FIELD['notes'] + 4), 0)
        machine.nor.bits[0xb0] = 0x12
        restart(machine)
        self.assertEqual((machine.word(RECORD + FIELD['notes'] + 4), machine.nor.bits[0xb0]), (0x12, 0x12))

    def test_notes_and_log(self):
        machine, out = booted(), 0x20200000
        machine.call('boot_note', 0, 0x18f00650)
        machine.call('boot_note', 4, 1)
        machine.call('boot_reset', REASON['restart'])
        restart(machine)
        self.assertEqual(field(machine, 'notes', machine.call('boot_last')), 0x18f00650)
        self.assertEqual(field(machine, 'notes'), 0)

        def read(start, size):
            machine.word(out, start)
            count = machine.call('boot_log_read', out, out + 16, size)
            return machine.word(out), bytes(machine.uc.mem_read(out + 16, count))
        _, text = read(0, 60000)
        self.assertEqual(text.count(b'R8-BOOT: TRIAL 300S'), 2)
        self.assertEqual(read(10, 20), (10, text[10:30]))
        self.assertEqual(read(len(text) + 99, 20), (len(text), b''))
        machine.uc.mem_write(0x20210000, b'0123456789abcdef' * 1100 + b'\0')
        machine.call('boot_write', 0x20210000)
        start, kept = read(0, 60000)
        self.assertGreater(start, 0)
        self.assertEqual(kept, (text + b'0123456789abcdef' * 1100)[start:])
        self.assertEqual(len(kept), 16384 - 8)

    def test_a_dead_uart_does_not_stop_a_reset(self):
        machine = booted()
        machine.registers[0x4000b018] = 0x20                    # transmit FIFO full, for ever
        machine.call('boot_reset', REASON['restart'])
        self.assertEqual(machine.end, 'reset')


class Stock(unittest.TestCase):
    """Our sequences next to the stock's, both executed."""

    def setUp(self):
        if not STOCK:
            self.skipTest('no stock files')

    def test_watchdog(self):
        theirs = stock_machine()
        theirs.call('hal_wdt_set_timeout_ms', 0, 8000)
        load = [v for a, v in theirs.writes() if a == WDT]
        self.assertTrue(not load or load[-1] in (8000 * 16384 // 1000, 8000 * 16384 // 1000 - 1), theirs.writes())
        theirs.log.clear()
        theirs.call('hal_wdt_start', 0)
        start = theirs.writes(WDT, WDT + 0x1000)
        unlocked = [w for w in start if w[0] != WDT + 0xc00]
        self.assertEqual(unlocked, [w for w in booted().writes(WDT, WDT + 0x1000)[:5] if w[0] != WDT + 0xc00])
        self.assertEqual((start[0], start[-1]), (FEED[0], FEED[2]))

    def test_feed(self):
        theirs = stock_machine()
        theirs.call('hal_wdt_set_timeout_ms', 0, 8000)
        theirs.call('hal_wdt_start', 0)
        theirs.log.clear()
        theirs.call('hal_wdt_ping', 0)
        self.assertEqual(theirs.writes(WDT, WDT + 0x1000), FEED)        # ours: Health.feeds

    def test_uart(self):
        theirs, ours = stock_machine(), booted()
        theirs.word(0xe000ed88, 0xf00000)
        theirs.call('nuttx_uart_open', 0, 921600, 0, 0)
        self.assertEqual(ours.writes(0x40000000, 0x40000050), theirs.writes(0x40000000, 0x40000050))
        for register in (0x24, 0x28, 0x38, 0x44):               # baud rate, interrupts
            values = [[v for a, v in m.writes(0x4000b000, 0x4000c000) if a == 0x4000b000 + register] for m in (ours, theirs)]
            self.assertEqual(*values, hex(register))

    def test_microseconds(self):
        theirs = stock_machine()
        before = theirs.us
        theirs.call('hal_sys_timer_delay_us', 5000)
        self.assertAlmostEqual(theirs.us - before, 5000, delta=10)


class Commit(unittest.TestCase):
    def test_not_in_a_trial(self):
        names = symbols(TRIAL)
        for name in ('boot_confirm', 'boot_request_rollback'):
            self.assertFalse([n for n in names if n.startswith(name)], name)
        self.assertIn('boot_guard', names)
        self.assertNotIn('boot_guard', symbols(COMMIT))

    def test_one_switch_at_a_time(self):
        both = {'boot_confirm': 'CONFIRM', 'boot_request_rollback': 'RECOVERY'}
        for macro, switch in (('BOOT_ALLOW_CONFIRM', 'CONFIRM'), ('BOOT_ALLOW_RECOVERY', 'RECOVERY'), ('STORAGE_WRITES', 'NAND-WRITES')):
            elf = compile_core(Path(FOLDER.name) / switch, macro + '=1')
            profile = pack_ota.check_image(flat(elf))
            self.assertEqual(pack_ota.switches(profile), {switch})
            self.assertEqual(' 300S' in profile['PROFILE'], switch != 'CONFIRM')        # what cannot stay ends by itself
            self.assertEqual({n for n in both if n in symbols(elf)}, {n for n, s in both.items() if s == switch})
            machine = booted(elf)
            machine.us = int(301e6)
            machine.call('boot_tick')
            self.assertEqual(machine.end == 'reset', switch != 'CONFIRM')
            with self.assertRaisesRegex(pack_ota.ImageError, f'--allow {switch.lower()}'):
                pack_ota.pack(flat(elf), pack_ota.STOCK, Path(FOLDER.name) / 'no.zip')

    def filled(self, state):
        machine = booted(COMMIT, state=state)
        block = bytearray(i * 37 & 255 for i in range(0x2000))
        block[0x20:0x28] = struct.pack('<II', OTAV, state)
        machine.uc.mem_write(0x30188000, bytes(block))
        machine.uc.mem_write(0x30186000, b'\x11' * 0x2000)
        machine.uc.mem_write(0x3018a000, b'\x22' * 0x2000)
        return machine, block

    def check(self, machine, block):
        self.assertEqual(bytes(machine.uc.mem_read(0x30188000, 0x2000)), bytes(block))
        self.assertEqual(bytes(machine.uc.mem_read(0x30186000, 0x2000)), b'\x11' * 0x2000)
        self.assertEqual(bytes(machine.uc.mem_read(0x3018a000, 0x2000)), b'\x22' * 0x2000)
        self.assertEqual(machine.nor.log, [('erase', 0x188000)] + [('program', 0x188000 + 512 * i) for i in range(16)])
        self.assertEqual(machine.nor.bits, {**machine.nor.bits, 0x04: 1 << 25 | 0xa0 << 4, 0x204: 1 << 19, 0x34: 0})

    def test_confirm(self):
        machine, block = self.filled(PEND)
        self.assertEqual(machine.call('boot_confirm'), 0)
        block[0x24:0x28] = b'\xff' * 4
        self.check(machine, block)
        machine.nor.log.clear()
        self.assertEqual(machine.call('boot_confirm'), 0)       # nothing left to write
        self.assertEqual(machine.nor.log, [])

    def test_rollback(self):
        machine, block = self.filled(PEND)
        machine.call('boot_request_rollback')
        self.assertEqual(machine.end, 'reset')
        block[0x24:0x28] = struct.pack('<I', RBK)
        self.check(machine, block)
        self.assertEqual(machine.registers[0x40080038], 0x810000)

    def test_recovery_writes_no_flash(self):
        machine, block = self.filled(IDLE)
        machine.call('boot_enter_installer')
        self.assertEqual(machine.end, 'reset')
        self.assertEqual(machine.nor.log, [])
        self.assertEqual(machine.registers[0x40080038], 0x810000)

    def test_one_chip_is_refused(self):
        machine, _ = self.filled(PEND)
        machine.nor.bits[0x204] = 0
        self.assertEqual(machine.call('boot_confirm') - (1 << 32), -19)
        self.assertEqual(machine.nor.log, [])


class Guard(unittest.TestCase):
    """An image that cannot confirm itself finds out that it is not on trial."""

    def start(self, magic=None, state=None, attempts=None, rest=None, broken=()):
        machine = Machine(TRIAL)
        block = bytearray(rest or b'\xff' * 0x2000)
        for at, value in ((0x20, magic), (0x24, state), (0x38, attempts)):
            if value is not None:
                struct.pack_into('<I', block, at, value)
        machine.uc.mem_write(0x30188000, bytes(block))
        machine.nor.broken = set(broken)
        restart(machine)
        return machine, block

    def asked(self, machine, block, erased):
        self.assertEqual((machine.end, field(machine, 'reason')), ('reset', REASON['rollback']))
        struct.pack_into('<II', block, 0x20, OTAV, RBK)
        if block[ROUNDS:ROUNDS + 4] == b'\xff' * 4:              # else it is somebody else's and stays
            block[ROUNDS] = 0xfe
        self.assertEqual(bytes(machine.uc.mem_read(0x30188000, 0x2000)), bytes(block))
        self.assertEqual(('erase', 0x188000) in machine.nor.log, erased)
        self.assertTrue(all(0x188000 <= at < 0x18a000 for _, at in machine.nor.log))
        self.assertEqual(machine.registers[0x40080038], 0x810000)
        self.assertEqual(machine.word(0x20100400), 0)
        self.assertEqual((field(machine, 'rescues'), field(machine, 'rescue_result')), (1, 0))
        self.assertIn(0x40190005, machine.regions.values())     # locked again

    def test_on_trial(self):
        machine = booted()
        self.assertEqual((machine.end, field(machine, 'rescues'), field(machine, 'stage'), machine.nor.log), (None, 0, 3, []))
        self.assertEqual(machine.writes(0x40190000, 0x40198000), [])

    def test_blank_or_idle_needs_no_erase(self):
        rest = bytes([255] * 0x40 + [i * 37 & 255 for i in range(0x1fc0)])
        for magic, state, attempts in ((None, None, None), (OTAV, None, None), (OTAV, IDLE, 1), (None, None, 0)):
            machine, block = self.start(magic, state, attempts, rest)
            self.asked(machine, block, False)
            self.assertEqual(machine.nor.log, [('program', 0x188000)])

    def test_other_states(self):
        rest = bytes(i * 37 & 255 for i in range(0x2000))
        for magic, state, attempts in ((OTAV, ADOP, 1), (OTAV, ADOP, 0), (0xffffffff, PEND, 1)):
            machine, block = self.start(magic, state, attempts, rest)
            self.asked(machine, block, True)
        for magic, state in ((0x12345678, PEND), (OTAV, 0x50454e45)):           # no record: our own count begins, whatever stood in its place
            machine, block = self.start(magic, state, 1, rest)
            block[ROUNDS:ROUNDS + 4] = b'\xff' * 4
            self.asked(machine, block, True)

    def trial(self, machine, block, marks):
        """The trial takes place, the record is as the installer left it, and every reset goes to the recovery."""
        struct.pack_into('<I', block, STARTS, 0xffffffff << marks & 0xffffffff)
        self.assertEqual((machine.end, field(machine, 'stage'), machine.call('boot_stuck'), machine.call('boot_may', 0)), (None, 3, 0, 0))
        self.assertEqual((bytes(machine.uc.mem_read(0x30188000, 0x2000)), machine.nor.log), (bytes(block), [('program', 0x188000)]))
        self.assertEqual((machine.registers[0x40080038], field(machine, 'pending'), field(machine, 'rescues')), (0x810000, 1, 0))
        self.assertIn(0x40190005, machine.regions.values())     # locked again

    def straight(self, machine, block, marks):
        """To the recovery at once, the record as it was."""
        struct.pack_into('<I', block, STARTS, 0xffffffff << marks & 0xffffffff)
        self.assertEqual((machine.end, field(machine, 'reason'), machine.registers[0x40080038], field(machine, 'stage')), ('reset', REASON['rollback'], 0x810000, 2))
        self.assertEqual((bytes(machine.uc.mem_read(0x30188000, 0x2000)), machine.nor.log), (bytes(block), [('program', 0x188000)]))

    def test_on_trial_but_not_counted(self):
        """The second stage does not count the starts as 1.0.7.22 does. However the first run ends, it ends in the recovery."""
        ends = {'time': lambda m: (setattr(m, 'us', int(301e6)), m.call('boot_tick')), 'fault': lambda m: m.call('boot_panic', 0, 0, 0, 0),
                'restart': lambda m: m.call('boot_reset', REASON['restart'])}
        for attempts in (0, 2, 0xffffffff):
            for name, end in ends.items():
                with self.subTest(attempts=attempts, end=name):
                    machine, block = self.start(OTAV, PEND, attempts, self.counted(0))
                    self.trial(machine, block, 1)
                    end(machine)
                    self.assertEqual((machine.end, machine.registers[0x40080038], machine.nor.log), ('reset', 0x810000, [('program', 0x188000)]))
        machine = booted()                                      # for comparison: counted as we know it
        machine.call('boot_reset', REASON['restart'])
        self.assertEqual((machine.registers[0x40080038], machine.nor.log), (0x10000, []))

    def test_not_counted_and_started_again(self):
        """The recovery was asked by the boot mode alone and starts us again. With the RAM: a trial, the plain way once more, then RBK! with an erase. Without it
        three trials before that. Then three rounds, then it stays. Old counts of earlier trials make no difference to the first start."""
        for old in (0, 3):
            for ram in (True, False):
                with self.subTest(old=old, ram=ram):
                    machine, block = self.start(OTAV, PEND, 0, self.counted(old, b'\xff'))
                    trials = 1 if ram else 3
                    for marks in range(1, trials + 1):
                        self.trial(machine, block, marks)
                        machine.call('boot_reset', REASON['trial'])
                        self.again(machine, ram)
                    self.straight(machine, block, trials + 1)
                    self.again(machine, ram)
                    struct.pack_into('<II', block, STARTS - 4, 0xffffffff, 0xffffffff)          # the old count is gone too
                    self.asked(machine, block, True)
                    for count in (2, 3):
                        self.again(machine, ram)
                        self.assertEqual((machine.end, field(machine, 'rescues'), machine.word(0x30188000 + ROUNDS)), ('reset', count, 0xffffffff << count & 0xffffffff))
                        self.assertEqual(machine.nor.log, [('program', 0x188000)])
                    self.again(machine, ram)
                    self.is_stuck(machine)

    def test_not_counted_many_times(self):
        """Every trial of five on such glasses comes back, and none is stuck at its first start. The fourth and fifth are left out, the sixth takes place."""
        machine, block = self.start(OTAV, PEND, 0, self.counted(0))
        seen = []
        for _ in range(6):
            seen.append((machine.end, machine.word(0x30188024), machine.registers[0x40080038]))
            on_trial(machine, PEND, 0)                          # the recovery has brought the old firmware back, and somebody installed the next trial
            self.again(machine, ram=False)
        self.assertEqual(seen, [(None, PEND, 0x810000)] * 3 + [('reset', PEND, 0x810000), ('reset', RBK, 0x810000), (None, PEND, 0x810000)])

    def test_not_counted_and_no_write(self):
        """The word in the block is a help, no condition. A write that fails touches nothing and changes nothing but the count without RAM."""
        for broken in ({0x02}, {0x02, 0x20}):
            machine, block = self.start(OTAV, PEND, 0, self.counted(0), broken)
            self.assertEqual((machine.end, machine.call('boot_stuck'), machine.registers[0x40080038], field(machine, 'pending')), (None, 0, 0x810000, 1))
            self.again(machine)
            self.straight(machine, block, 0)
        machine = Machine(TRIAL)                                # one chip: not even a try
        on_trial(machine, PEND, 0)
        machine.nor.bits[0x204] = 0
        restart(machine)
        self.assertEqual((machine.end, machine.call('boot_stuck'), machine.nor.log, machine.registers[0x40080038]), (None, 0, [], 0x810000))
        rest = self.counted(0)
        struct.pack_into('<I', rest, STARTS, 0x12345678)        # in use for something else: it stays
        machine, block = self.start(OTAV, PEND, 0, rest)
        self.assertEqual((machine.end, machine.nor.log, machine.registers[0x40080038]), (None, [], 0x810000))
        self.again(machine)
        self.assertEqual((machine.end, machine.nor.log, bytes(machine.uc.mem_read(0x30188000, 0x2000))), ('reset', [], bytes(block)))

    def test_a_reading_that_goes_wrong(self):
        """Once, at any of the three words: it is a trial all the same, and nothing is written."""
        for at, right in ((0x20, OTAV), (0x24, PEND), (0x38, 1)):
            for before in range(1, 4):
                machine = Machine(TRIAL)
                on_trial(machine)
                machine.flaky({0x30188000 + at: [right] * before + [0xffffffff, right]})
                restart(machine)
                self.assertEqual((machine.end, field(machine, 'stage'), machine.call('boot_stuck'), machine.nor.log, field(machine, 'pending')), (None, 3, 0, [], 0))

    def test_a_sector_cut_off_in_an_erase(self):
        """Words that read differently each time, and zeros where our count should be: it is written anew with an erase, the rest as most readings say."""
        rest = bytearray(i * 37 & 255 for i in range(0x2000))
        for at in (ROUNDS, STARTS):
            struct.pack_into('<I', rest, at, 0)
        for state, unsure in ((0x7ffdfeff, 0x30188024), (0x7ffdfeff, 0x30189ffc), (IDLE, 0x30188040)):
            machine = Machine(TRIAL)
            machine.uc.mem_write(0x30188000, bytes(rest))
            on_trial(machine, state, 0xffffffff)
            block = bytearray(machine.uc.mem_read(0x30188000, 0x2000))
            good = machine.word(unsure)
            # the record is read three times (entry, twice by the guard); the sector three times after that: the middle one is wrong
            machine.flaky({unsure: [good] * ((3 if unsure == 0x30188024 else 0) + 1) + [good ^ 0x10, good]})
            restart(machine)
            if state != IDLE:
                block[ROUNDS:ROUNDS + 4] = b'\xff' * 4
            self.asked(machine, block, True)
        for state in (0xffffffff, IDLE):                        # zeros in the place of our count are not 32 rounds
            rest = self.counted(0)
            struct.pack_into('<I', rest, ROUNDS, 0)
            machine, block = self.start(OTAV, state, 0xffffffff, rest)
            self.asked(machine, block, False)

    def again(self, machine, ram=True, **words):
        """The second stage starts us once more, with the RAM as it was or overwritten."""
        for at, value in words.values():
            machine.word(0x30188000 + at, value)
        if not ram:
            machine.uc.mem_write(RECORD, b'\x5a' * 0x6000)
        machine.nor.log.clear()
        restart(machine)

    def is_stuck(self, machine):
        self.assertEqual((machine.end, field(machine, 'stage'), machine.call('boot_stuck'), machine.call('boot_may', 0), machine.call('boot_trial_left')),
                         (None, 3, 1, 1, 0))

    def test_three_rounds_then_it_stays(self):
        """However much of it the second stage forgets, as long as the RAM or our word in the block is left. The stock changes words one by one, so
        an old one that clears the state leaves our word."""
        forgets = {'nothing': {}, 'the state': {'state': (0x24, IDLE)}, 'the magic': {'magic': (0x20, 0xffffffff)}}
        for name, words in forgets.items():
            for ram in (True, False):
                with self.subTest(forgets=name, ram=ram):
                    machine, _ = self.start()
                    for count in (1, 2, 3):
                        self.assertEqual((machine.end, field(machine, 'rescues'), machine.word(0x30188000 + ROUNDS)), ('reset', count, 0xffffffff << count & 0xffffffff))
                        self.assertEqual(machine.nor.log, [('program', 0x188000)])
                        self.again(machine, ram, **words)
                    self.is_stuck(machine)
                    self.assertEqual(machine.nor.log, [])
                    self.again(machine, ram, **words)           # e.g. the key: still stuck
                    self.is_stuck(machine)
        machine, _ = self.start()                               # all of the block, but not the RAM
        for count in (1, 2, 3):
            self.assertEqual((machine.end, field(machine, 'rescues')), ('reset', count))
            machine.uc.mem_write(0x30188000, b'\xff' * 0x2000)
            self.again(machine)
        self.is_stuck(machine)

    def test_stuck(self):
        machine, _ = self.start(OTAV, RBK, 1, self.counted(3))
        self.is_stuck(machine)
        machine.us = int(4000e6)
        for _ in range(3):
            for part in (UI, INPUT, LINK):
                machine.call('boot_alive', part)
            machine.call('boot_tick')
        self.assertIsNone(machine.end)
        self.assertEqual(field(machine, 'feeds') > 3, True)
        machine.call('boot_reset', REASON['restart'])
        for attempts in (1, 0):                                 # the same image installed again, the RAM still knows the three rounds
            on_trial(machine, PEND, attempts)
            self.again(machine)
            self.assertEqual((machine.end, machine.call('boot_stuck'), machine.call('boot_may', 0), field(machine, 'rescues')), (None, 0, 0, 0))
            machine.word(RECORD + FIELD['rescues'], 3)

    @staticmethod
    def counted(rounds, fill=b'\xff'):
        block = bytearray(fill * 0x2000)
        struct.pack_into('<I', block, ROUNDS, 0xffffffff << rounds & 0xffffffff)
        return block

    def test_a_word_that_is_not_ours(self):
        """Then the count is in the RAM alone, and without it one request that was passed over is enough."""
        rest = self.counted(0)
        struct.pack_into('<I', rest, ROUNDS, 0x12345678)
        machine, _ = self.start(rest=rest)
        self.assertEqual((machine.end, machine.word(0x30188000 + ROUNDS)), ('reset', 0x12345678))
        self.again(machine, ram=False)
        self.is_stuck(machine)
        self.assertEqual(machine.nor.log, [])

    def test_installer(self):
        """The way out of being stuck: the request for the rollback is taken back, then the same bits as the stock's sys_otaMode_enter."""
        for state in (RBK, ADOP, IDLE):
            machine, block = self.start(OTAV, state, 2, self.counted(3, b'\x5f'))
            self.is_stuck(machine)
            machine.call('boot_enter_installer')
            self.assertEqual((machine.end, field(machine, 'reason')), ('reset', REASON['recovery']))
            struct.pack_into('<II', block, 0x20, OTAV, IDLE)
            struct.pack_into('<I', block, ROUNDS, 0xffffffff)
            self.assertEqual(bytes(machine.uc.mem_read(0x30188000, 0x2000)), bytes(block))
            self.assertEqual((machine.registers[0x40080038], machine.word(0x20100400)), (0x810000, 0))
            self.again(machine)                                 # the recovery found nothing to install
            self.is_stuck(machine)
            self.assertEqual(machine.nor.log, [])

    def test_installer_without_a_write(self):
        """The block stays as it is. The recovery then rolls back or installs, and either is better than to stay."""
        for words, rest in (((None,) * 3, b'\xff' * 0x2000), ((OTAV, RBK, 1), self.counted(3)), ((OTAV, ADOP, 0xffffffff), self.counted(0))):
            machine, block = self.start(*words, rest=rest, broken={0x02, 0x20})
            self.is_stuck(machine)
            machine.call('boot_enter_installer')
            self.assertEqual((machine.end, field(machine, 'reason'), machine.registers[0x40080038]), ('reset', REASON['recovery'], 0x810000))
            self.assertEqual(bytes(machine.uc.mem_read(0x30188000, 0x2000)), bytes(block))

    def test_installer_is_closed(self):
        """On trial nothing happens, with every switch combination that has no --recovery."""
        for elf in (TRIAL, compile_core(Path(FOLDER.name) / 'closed', 'STORAGE_WRITES=1'), compile_core(Path(FOLDER.name) / 'closed2', 'BOOT_ALLOW_CONFIRM=1')):
            machine = booted(elf)
            machine.log.clear()
            machine.call('boot_enter_installer')
            self.assertEqual((machine.end, machine.call('boot_may', 0), machine.call('boot_may', 1), machine.nor.log, machine.writes(0x40000000, 0x5fffffff)),
                             (None, 0, 1, [], []))

    def test_what_cannot_be_written(self):
        """No request, no count in the block, and nobody knows whether the RAM survives: it stays up at once."""
        for broken in ({0x02}, {0x02, 0x20}):
            machine, _ = self.start(broken=broken)
            self.assertEqual((field(machine, 'rescue_result') - (1 << 32), field(machine, 'rescues')), (-5, 1))
            self.is_stuck(machine)
            self.assertEqual(machine.registers.get(0x40080038, 0) & 0x800000, 0)
            self.assertIn(0x40190005, machine.regions.values())

    def test_checks_before_the_write(self):
        for address, value, error in ((0x30190000, 0xffffffff, -6), (None, 0, -19)):
            machine = Machine(TRIAL)
            if address:
                machine.word(address, value)
            else:
                machine.nor.bits[0x204] = 0
            restart(machine)
            self.assertEqual((field(machine, 'rescue_result') - (1 << 32), machine.nor.log), (error, []))
            self.is_stuck(machine)

    def test_every_image_that_cannot_confirm_has_it(self):
        for switch in ('STORAGE_WRITES', 'BOOT_ALLOW_RECOVERY'):
            machine = booted(compile_core(Path(FOLDER.name) / f'guard-{switch}', switch + '=1'), state=IDLE)
            self.assertEqual((machine.end, machine.word(0x30188024)), ('reset', RBK))
        machine = booted(compile_core(Path(FOLDER.name) / 'guard-none', 'BOOT_ALLOW_CONFIRM=1'), state=IDLE)
        self.assertEqual((machine.end, machine.nor.log), (None, []))


class Report(unittest.TestCase):
    def test_answers(self):
        """nuttx/rayneo_report.c on this computer, with sanitizers."""
        program, here, shim = Path(FOLDER.name) / 'report', Path(__file__).resolve().parent, Path(FOLDER.name) / 'report-shim'
        shim.mkdir()
        (shim / 'rayneo_release.h').write_text('')
        (shim / 'malloc.h').write_text('#pragma once\nstruct mallinfo { int fordblks, mxordblk; };\nstruct mallinfo mallinfo(void);\n')
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', f'-I{shim}', f'-I{ROOT / "bsp"}', f'-I{ROOT / "nuttx"}',
                        '-DBSP_DISPLAY', '-DBSP_MOTION', '-DBSP_POWER', here / 'report_host.c', ROOT / 'nuttx/rayneo_report.c', '-o', program], check=True)
        lines = [line.split(' ', 2) for line in subprocess.run([program], check=True, capture_output=True, text=True).stdout.splitlines()]
        self.assertEqual(lines.pop(), ['reset', '2'])           # BOOT_TRIAL_OVER, after the last answer
        self.assertEqual([(a, b) for a, b, _ in lines], [('243', '3')] * 2 + [('243', '4')] * 6 + [('243', '5')] * 3 + [('243', '6')] * 4)
        self.assertEqual([json.loads(rest) for _, _, rest in lines[11:]], [{'end': 0}] * 3 + [{'end': 1}])
        board, without, longest = (json.loads(rest) for _, _, rest in lines[8:11])
        self.assertEqual(board, {
            'ms': 4711, 'left': 271, 'idle': 4500, 'wakes': 4600, 'heap': [900000, 800000],
            'battery': {'percent': 77, 'state': 1, 'source': 0, 'readings': 5, 'errors': 0, 'mv': [3900, 3910], 'ma': [-21, -19], 'celsius': [24, 25], 'level': [20000, 20100],
                        'status': ['0002', '0000'], 'protection': ['0000', '0000'],
                        'now': {'ua': [-20500, None], 'average': [-18000, None], 'mv': [3905, None], 'source': 0}},
            'screen': {'state': 1, 'error': 0, 'id': '87', 'level': 127, 'step': 7, 'auto': 1, 'frames': 12, 'errors': 0, 'timeouts': 0, 'repairs': 0},
            'input': {'lux': 456, 'light': 1, 'crown': 'a1', 'counts': -1234, 'folded': 0, 'pressed': 0, 'errors': 3, 'lost': 0, 'boost': -5, 'locks': 2},
            'motion': {'chip': 1, 'id': '81', 'running': 1, 'angle': -123, 'tilt': 55, 'samples': 99, 'errors': 0, 'ups': 0}})
        board['battery']['now'] = {'error': -16}
        self.assertEqual(without, board)                        # the power thread kept the gauges
        self.assertEqual((longest['ms'], longest['motion']['ups']), (0xffffffff, 0xffffffff))
        first, full = (json.loads(rest) for _, _, rest in lines[:2])
        self.assertEqual((first['profile'], first['left'], first['last'], first['now']['boots'], first['now']['pmu'], first['now']['remap'], first['now']['pins']),
                         ('TRIAL 300S', 271, None, 7, '18f00650', '00000002', ['00000000', '00003800', '00000000']))
        self.assertEqual(full['last']['remap'], 'ffffffff')
        self.assertEqual(first['now']['analog'], {'state': 'undone', 'result': -5, 'stage': 4, 'intact': 1, 'skipped': 0, 'slow': 0, 'core': 0, 'dll': ['00000000'] * 2, 'clock': ['00000001', '00000000'],
                                                  'set': ['2c16 0800 1000 1000'], 'range': [1, 2], 'delay': ['0104 0105', '0100 0100', '0104 0105', '0100 0100'], 'works': '000e 001f 0007',
                                                  'stride': 4, 'window': [0, 2, 1, 2], 'dllSlow': '0048', 'back': '0000004a', 'wrong': [0, -1, 3], 'at': ['00000000', '00000000', '3a100010'], 'us': 61,
                                                  'checks': 9, 'lost': 0, 'lostAt': '00000000'})
        self.assertEqual((len(full['last']['analog']['set']), full['last']['analog']['skipped'], full['last']['analog']['works']), (16, 0xffffffff, ' '.join(['ffff'] * 16)))
        self.assertEqual((first['source'], first['now']['pending'], full['last']['pending']), ('0123456789' * 4, 0, 0xffffffff))
        self.assertEqual(full['last']['panic']['file'], '?' * 32)
        self.assertEqual((full['last']['panic']['line'], full['last']['rescue']), (0xffffffff, -1))
        log = bytes((i * 7 + i // 256) & 255 for i in range(40000))
        pieces = [(json.loads(rest.split(' ')[0]), bytes.fromhex(rest.split(' ')[1])) for _, _, rest in lines[2:8]]
        self.assertEqual([p['from'] for p, _ in pieces], [20000, 21024, 22048, 23000, 20000, 20000])
        self.assertEqual([p['more'] for p, _ in pieces], [1, 1, 0, 0, 1, 1])
        self.assertEqual(b''.join(data for _, data in pieces[:4]), log[20000:23000])
        self.assertTrue(all(p['size'] == len(data) for p, data in pieces))


class Clock(unittest.TestCase):
    """The time and the phone on the home page: nuttx/kris_ui.c on this computer, with sanitizers."""
    @classmethod
    def setUpClass(cls):
        cls.program, here = Path(FOLDER.name) / 'ui', Path(__file__).resolve().parent
        (Path(FOLDER.name) / 'rayneo_release.h').write_text('#define RAYNEO_KRIS_LENS 1\n')
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', f'-I{FOLDER.name}', f'-I{ROOT / "nuttx"}',
                        f'-I{ROOT / "src"}', here / 'ui_host.c', ROOT / 'nuttx/kris_ui.c', '-o', cls.program], check=True)

    def page(self, *steps):
        """Steps (ms passed, utc, seconds east[, gesture]); returns (number of pictures so far, time, date) after each."""
        return [line[:3] for line in self.lines(*((*step, *(-1,) * (4 - len(step)), 0) for step in steps))]

    def lines(self, *steps):
        """Steps (ms passed, utc, seconds east, gesture, a phone has registered); returns (pictures, time, date, line about the phone, foot) after each."""
        text = ''.join('%d %d %d %d %d\n' % step for step in steps)
        lines = subprocess.run([self.program], input=text, check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(len(lines), len(steps))
        return [(int(n), *rest) for n, *rest in (line.split('|') for line in lines)]

    def test_phone(self):
        """Registered or not, without R7's hello, which our app never sends."""
        seen = self.lines(*((500, 0, 0, -1, phone) for phone in (0, 1, 1, 0, 0, 1)))
        self.assertEqual([(line[0], line[3]) for line in seen], [(1, '手机未连接'), (2, '手机已连接'), (2, '手机已连接'), (3, '手机未连接'), (3, '手机未连接'), (4, '手机已连接')])
        open_page = [(500, 0, 0, 0, 1)] * 3                                                             # home, launcher, "sessions", a click on it
        connected, gone = self.lines(*open_page, (500, 0, 0, -1, 1), (500, 0, 0, -1, 0))[-2:]
        self.assertEqual((connected[3:], gone[3]), (('暂无内容', '手机未响应'), '请连接手机'))

    @staticmethod
    def utc(*when):
        return int(datetime(*when, tzinfo=timezone.utc).timestamp())

    def test_unknown(self):
        self.assertEqual(self.page((1000, 0, 0), (1000, 0, 0), (1000, 0, 28800)), [(1, '--:--', '等待手机校时')] * 2 + [(2, '--:--', '等待手机校时')])

    def test_zones(self):
        for when, hours, time, date in (
                ((2026, 12, 8, 15, 59, 59), 8, '23:59', '12月8日 星期二'),
                ((2026, 12, 8, 16, 0, 0), 8, '00:00', '12月9日 星期三'),                  # midnight in the zone, not in UTC
                ((2026, 12, 8, 18, 45, 0), 5.5, '00:15', '12月9日 星期三'),               # India
                ((2026, 12, 8, 18, 15, 0), 5.75, '00:00', '12月9日 星期三'),              # Nepal
                ((2027, 1, 1, 3, 29, 0), -3.5, '23:59', '12月31日 星期四'),               # Newfoundland, a year back
                ((2027, 1, 1, 3, 30, 0), -3.5, '00:00', '1月1日 星期五'),
                ((2028, 3, 1, 7, 59, 0), -8, '23:59', '2月29日 星期二'),                  # leap day
                ((2026, 12, 8, 10, 0, 0), 14, '00:00', '12月9日 星期三'),
                ((2026, 12, 8, 11, 59, 0), -12, '23:59', '12月7日 星期一'),
                ((2026, 12, 8, 0, 5, 0), 0, '00:05', '12月8日 星期二 UTC')):              # no phone has said a zone
            with self.subTest(when=when, hours=hours):
                self.assertEqual(self.page((1000, self.utc(*when), int(hours * 3600)))[0][1:], (time, date))

    def test_dates_against_python(self):
        start, names = self.utc(2024, 1, 1), '一二三四五六日'
        for east in (28800, 19800, -12600):
            times = range(start, self.utc(2100, 1, 1) - 1, 86400 * 5 + 3600 * 7 + 60 * 11 + 13)
            for utc, (_, time, date) in zip(times, self.page(*((1000, utc, east) for utc in times))):
                local = datetime.fromtimestamp(utc, timezone(timedelta(seconds=east)))
                self.assertEqual((time, date), (f'{local:%H:%M}', f'{local.month}月{local.day}日 星期{names[local.weekday()]}'))

    def test_set_while_the_page_is_open(self):
        morning = self.utc(2026, 12, 8, 0, 29, 58)
        seen = self.page((1000, 0, 0), (500, morning, 0), (500, morning, 28800), (500, morning + 1, 28800), (500, morning + 1, 28800),
                         (500, morning + 2, 28800), (500, morning - 7200, 28800), (500, morning - 7200, -12600))
        self.assertEqual(seen, [(1, '--:--', '等待手机校时'), (2, '00:29', '12月8日 星期二 UTC'), (3, '08:29', '12月8日 星期二'),
                                (3, '08:29', '12月8日 星期二'), (3, '08:29', '12月8日 星期二'),         # nothing new to draw
                                (4, '08:30', '12月8日 星期二'),                                         # the next minute
                                (5, '06:29', '12月8日 星期二'), (6, '18:59', '12月7日 星期一')])        # set back; another zone

    def test_midnight_while_the_page_is_open(self):
        before = self.utc(2026, 12, 31, 18, 29, 59)
        self.assertEqual(self.page((1000, before, 19800), (500, before, 19800), (500, before + 1, 19800)),
                         [(2, '23:59', '12月31日 星期四')] * 2 + [(3, '00:00', '1月1日 星期五')])

    def test_set_while_another_page_is_open(self):
        noon = self.utc(2026, 12, 8, 4, 0, 0)
        seen = self.page((1000, 0, 0), (1000, 0, 0, 2), (1000, noon, 28800), (1000, noon + 60, 28800), (1000, noon + 61, 28800, 3))
        self.assertEqual(seen, [(1, '--:--', '等待手机校时')] + [(2, '', '')] * 3 + [(3, '12:01', '12月8日 星期二')])


class Package(unittest.TestCase):
    def test_refusals(self):
        good = flat(TRIAL)
        self.assertEqual(pack_ota.check_image(good)['SOURCE'], 'a' * 40)
        for at, value in ((0, 0xbe57ec1c), (4, 0), (16, 0x47004801), (len(good) - 8, 0), (12, 0x30190000 + len(good))):
            bad = bytearray(good)
            struct.pack_into('<I', bad, at, value)
            with self.assertRaises(pack_ota.ImageError, msg=at):
                pack_ota.check_image(bytes(bad))
        with self.assertRaises(pack_ota.ImageError):
            pack_ota.check_image(good + bytes(pack_ota.PARTITION))
        hooks = compile_core(Path(FOLDER.name) / 'hooks', 'BOOT_TEST_HOOKS=1')
        out = Path(FOLDER.name) / 'no.zip'
        for image, text in ((flat(hooks), 'on purpose'), (flat(COMMIT), '--allow nand-writes')):
            with self.assertRaisesRegex(pack_ota.ImageError, text):
                pack_ota.pack(image, pack_ota.STOCK, out)
            self.assertFalse(out.exists())
        with self.assertRaisesRegex(pack_ota.ImageError, '--allow confirm'):
            pack_ota.pack(flat(COMMIT), pack_ota.STOCK, out, ['nand-writes', 'recovery'])
        every = [name.lower() for name in pack_ota.SWITCHES]
        for name in every:                              # each switch needs its own word
            with self.assertRaisesRegex(pack_ota.ImageError, f'--allow {name}$'):
                pack_ota.pack(flat(COMMIT), pack_ota.STOCK, out, [other for other in every if other != name])
        for value, text in (('0x2f', '--allow motion$'), ('0x3f', 'MOTION')):          # the lens page's announcement; 0x3f: there are no sprites
            with self.assertRaisesRegex(pack_ota.ImageError, text):
                pack_ota.pack(flat(compile_core(Path(FOLDER.name) / f'motion-{value}', f'LENS_MOTION={value}', 'LENS_REVISION=105')), pack_ota.STOCK, out)
        for number in (None, 7, 99, 200, 300, 2010):           # the glasses get 201 to 299: KRIS-NUTTX/201, apart from the other route's 101 to 108
            image = flat(compile_core(Path(FOLDER.name) / f'number-{number}', 'BUILD_SOURCE=' + 'a' * 40, *([f'BUILD_NUMBER={number}'] if number else [])))
            with self.assertRaisesRegex(pack_ota.ImageError, f'BUILD={number or 0}: .*--allow build-number$'):
                pack_ota.pack(image, pack_ota.STOCK, out)
        pack_ota.pack(image, pack_ota.STOCK, out, ['build-number'])
        out.unlink()
        for source in (None, 'ALTERED', 'a' * 12):              # not of one commit: only for the emulator, and only when said
            image = flat(compile_core(Path(FOLDER.name) / f'source-{source}', *([f'BUILD_SOURCE={source}'] if source else [])))
            with self.assertRaisesRegex(pack_ota.ImageError, f'SOURCE={source or "TREE"}.*--allow unreleased$'):
                pack_ota.pack(image, pack_ota.STOCK, out)
        self.assertFalse(out.exists())
        with self.assertRaises(subprocess.CalledProcessError):         # a trial does not charge (boot.h: #error)
            compile_core(Path(FOLDER.name) / 'charges', 'CHARGE_WRITES=1')
        endless = good.replace(b'PROFILE=TRIAL 300S\n', b'PROFILE=TRIAL\n     ')
        self.assertNotEqual(endless, good)
        with self.assertRaisesRegex(pack_ota.ImageError, 'must end by itself'):
            pack_ota.check_image(endless)

    def test_only_the_ap_changes(self):
        if not STOCK:
            self.skipTest('no stock files')
        import zipfile
        out = Path(FOLDER.name) / 'trial.zip'
        stock = json.loads((pack_ota.STOCK / 'OtaFileInfo.json').read_text())
        for whole in (False, True):             # by default only our AP and the resources: no image the recovery would write before the AP
            out.unlink(missing_ok=True)
            pack_ota.pack(flat(TRIAL), pack_ota.STOCK, out, ap_only=not whole)
            with zipfile.ZipFile(out) as archive:
                ours = json.loads(archive.read('OtaFileInfo.json'))
                kept = [r for r in stock if r['Name'] != 'nuttx_ap.bin' and (whole or r['BurnMode'] == 3)]
                self.assertEqual([r for r in ours if r['Name'] != 'nuttx_ap.bin'], kept)
                self.assertEqual([r['Name'] for r in ours], [r['Name'] for r in stock if whole or r['Name'] == 'nuttx_ap.bin' or r['BurnMode'] == 3])
                self.assertEqual(archive.namelist(), ['OtaFileInfo.json', *(r['Name'] for r in ours)])
                self.assertEqual(len(ours), 14 if whole else 9)
                self.assertNotIn('nuttx_ota.bin', archive.namelist())
                self.assertEqual(archive.read('nuttx_ap.bin'), flat(TRIAL))


if __name__ == '__main__':
    unittest.main()
