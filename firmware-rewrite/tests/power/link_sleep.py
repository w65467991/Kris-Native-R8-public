#!/usr/bin/env python3
"""The link over deep sleep: tests/bt/emulator.py as it is, with the models of a deep sleep added to its Renode (Battery.cs: the wake
masks gate the WFI, the 6 MHz counter stands still, the PSRAM controller has its power-down state, the watchdog runs). Same arguments,
same Python (lens-native/bench/.venv), same lock. With an image built with --deep-sleep the processor sleeps deeply between the radio's
events; everything tests/bt/emulator.py checks must still hold. The diary of the models is RUN/battery.log beside Renode's log.

  link_sleep.py IMAGE OUT --rounds 20 --app REF.json --microphone REF-MIC.json"""
import functools
import importlib.util
import os
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'bt'))
spec = importlib.util.spec_from_file_location('bt_emulator', HERE.parent / 'bt/emulator.py')
bt = importlib.util.module_from_spec(spec)
sys.modules['bt_emulator'] = bt
spec.loader.exec_module(bt)

spec = importlib.util.spec_from_file_location('power_emulator', HERE / 'emulator.py')
power = importlib.util.module_from_spec(spec)
spec.loader.exec_module(power)


def with_sleep(flash, folder):
    os.environ['RAYNEO_RUN'] = str(Path(folder).resolve())          # where Battery.cs writes its diary
    return flash(folder) + [f'include @{HERE}/Battery.cs', *power.SLEEP.splitlines()]


bt.flash = functools.partial(with_sleep, bt.flash)

if __name__ == '__main__':
    bt.main()
