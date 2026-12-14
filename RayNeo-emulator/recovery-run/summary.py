"""One line per scenario of a batch, from the result.json files: what each boot ended with and which AP is there at the end."""

import json
import sys
from pathlib import Path


def line(path):
    r = json.loads(path.read_text())
    steps = []
    for b in r['boots']:
        what = 'AP' if b['ap_entered'] else 'recovery'
        end = {'reset:chip': 'resets', 'reset:watchdog': 'watchdog reset', 'time-limit': 'still runs', 'power-cut': 'POWER CUT'}.get(b['end'], b['end'])
        steps.append(f"{what} {end} [{b['before']['state']}/{b['before']['attempts'][-1]} -> {b['after']['state']}/{b['after']['attempts'][-1]}]")
    return f"{path.parts[-3]} {r['scenario']}: end AP = {r['end_ap']}, sha256 {r['ap_partition_sha256'][:16]}\n    " + '\n    '.join(steps)


if __name__ == '__main__':
    for result in sorted(Path(sys.argv[1]).glob('*/*/result.json')):
        print(line(result))
