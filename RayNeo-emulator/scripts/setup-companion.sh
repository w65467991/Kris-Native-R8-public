#!/bin/sh
# Install into the checkout only. PYTHON may point to a Python 3.12+ executable.
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
venv="$root/.local/companion"
if [ ! -x "$venv/bin/python" ]; then
    "${PYTHON:-python3.12}" -m venv "$venv"
fi
"$venv/bin/python" -m ensurepip --upgrade
exec "$venv/bin/python" -m pip install 'bumble==0.0.236' 'rootcanal==1.13.0' 'littlefs-python==0.19.1' 'fonttools>=4.55,<5' 'av==16.0.1'
