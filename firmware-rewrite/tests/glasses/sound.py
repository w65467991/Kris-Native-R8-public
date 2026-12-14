#!/usr/bin/env python3
"""sound.py RUN: turns each RUN/*.messages of trial.py into a .wav with the decoder of our app. Time for it is after the trial."""

import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def decode(run):
    spec = importlib.util.spec_from_file_location('audio_run', HERE.parent / 'audio/run.py')
    audio = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(audio)
    with tempfile.TemporaryDirectory() as name:
        (Path(name) / 'main.swift').write_bytes((HERE / 'sound.swift').read_bytes())                     # the name that may hold statements
        subprocess.run(['swiftc', '-O', '-suppress-warnings', '-o', f'{name}/sound', f'{name}/main.swift', HERE.parent / 'audio/app_rest.swift', *audio.APP_FILES], check=True)
        return subprocess.run([f'{name}/sound', *sorted(run.glob('*.messages'))], check=True, capture_output=True, text=True).stdout


if __name__ == '__main__':
    if len(sys.argv) != 2: sys.exit(__doc__)
    print(decode(Path(sys.argv[1])), end='')
