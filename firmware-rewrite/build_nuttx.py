#!/usr/bin/env python3
"""Build the AP of the glasses: NuttX 12.10.0, our chip and board, the drivers in bsp/ and the UI in nuttx/.

Needs arm-none-eabi-gcc with binutils, GNU make 4, clang for NuttX's own tools, and the owner's stock 1.0.4.12
package for the radio core's program. Sources and the Kconfig tool are fetched once and checked by their digests.

The default is a TRIAL image: it does not write NAND, confirm itself, charge or switch off, and resets after --trial-seconds. The only
thing it writes to NOR is the request for the old firmware, if it finds that it is not on trial. If that leads nowhere it is stuck: then it
stays up, charges, and takes a package from the phone (bsp/boot.h, boot_may). --nand-writes, --confirm, --recovery, --charge-writes and
--power-off each open one thing without that. What was built is printed at the end and stands in the image (pack_ota.py reads
it), in its start-up log and in the name of the .bin file.

An image for the glasses is built with --release COMMIT: from an export of that commit, in an empty work directory. Only such an image names its commit,
and pack_ota.py packs no other without being told so.
"""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
import zlib

from build import ROOT, write_sim_image
from pack_ota import MOTION, REVISIONS, STOCK, SWITCHES, check_image, switches

SOURCE = ROOT / 'build/nuttx-sources'
WORK = ROOT / 'build/nuttx'
TOOLS = ROOT / 'build/nuttx-tools'
BOARD = ROOT / 'board'
BSP = ROOT / 'bsp'
PORT = ROOT / 'nuttx'
GITHUB = 'https://github.com/'
ARCHIVES = {
    'nuttx-12.10.0.tar.gz': (GITHUB + 'apache/nuttx/archive/refs/tags/nuttx-12.10.0.tar.gz',
                             '1818e51a03fa03eff9e297a74bc82c61991b5388f1038bfb32e46ae2d2bccf01'),
    'nuttx-apps-12.10.0.tar.gz': (GITHUB + 'apache/nuttx-apps/archive/refs/tags/nuttx-12.10.0.tar.gz',
                                  'b9e5f0a7cb98f8252889f4b04c9136de0b07bc8faa48e84dd371f778f31607fe'),
    'littlefs-v2.11.3.tar.gz': (GITHUB + 'littlefs-project/littlefs/archive/refs/tags/v2.11.3.tar.gz',
                                '15521be8aaed133c453e7337714e029a9f62480ab41f59c4ba5d18297a076207'),
}
KCONFIGLIB = ('https://files.pythonhosted.org/packages/8a/f1/d98a89231e779b079b977590efcc31249d959c8f1d4b5858cad69695ff9c/kconfiglib-14.1.0-py2.py3-none-any.whl',
              'edcd35a20e7e138a9a9e96149027f805f785e818d2eae400b6fa8b0c8845114a')
OPENAMP = {
    'open-amp': ('c468328487a1e0596307a5ef7172756819e15745',
                 '0bd197bd578d597167f463d57eec2100c05b40baaf1bd0ef489443cf6fdcef42'),
    'libmetal': ('a4bce3507502a7eb9e29bafe0eb174ed5c4316e9',
                 'e38e27f8902c396192638702ac09608e9bc885c60807ac506614ef65b4f195bb'),
}
BTH_FILES = ('board.c',)       # --bth: the AP side of the Bluetooth-host core (docs/hw/audio-dsp.md, D5)
# Keep dsp.h in every profile for the inline idle-loop getter.
DSP_FILES = ('dsp.c', 'dsp_link.c', 'dsp_link.h', 'dsp_port.h', 'dsp_windows.h', 'smf.c', 'smf.h',
             'audio_dsp.c', 'audio_dsp.h', 'dsp_licence.c', 'dsp_libraries.S')
DSP_WAKEUP = ('pil_algo_wakeup_dll_nand.dll', 287560,
              'd1594cb8658b228e52c2606d02f1eab696d35a11ed42ddcb725e76a745f5550f')
DSP_UP = {
    # The package path is relative to the owner's .local directory.
    # None uses --stock, the package that supplies the installed resources.
    '1.0.4.12': (None, ('pil_algo_up_demo_nand.dll', 504388,
                       'e266726fe055ac6ec6f785a9440e8da7421402f2b4d3d7889039ad9b94e119c2')),
    # D4: the newest algorithm library (Elevoc V026). The DSP image, the wake-up library and the script stay
    # 1.0.4.12's: the first two are identical in both packages, the script is the one on the glasses.
    '1.0.7.22': ('rayneo-ota/downloads/Strix-OS-1.0.7.22-original', ('pil_algo_up_demo_nand.dll', 513132,
                 '8c375d5681c9e69a27306de614372adfd82ba502c0cb7b535261caa40e52bad9')),
}


def replace_once(path, original, replacement):
    text = path.read_text(encoding='utf-8')
    if replacement in text:
        return
    if text.count(original) != 1:
        raise ValueError(f'unexpected NuttX source: {path}')
    path.write_text(text.replace(original, replacement), encoding='utf-8')


# ---- sources and tools ------------------------------------------------------------------------------------


def fetch(path, url, digest):
    if not path.is_file():
        if url is None:
            raise SystemExit(f'missing offline source archive: {path}')
        path.parent.mkdir(parents=True, exist_ok=True)
        part = path.with_name(path.name + '.part')
        print(f'fetching {url}')
        urllib.request.urlretrieve(url, part)
        part.rename(path)
    found = hashlib.sha256(path.read_bytes()).hexdigest()
    if found != digest:
        raise SystemExit(f'{path}: SHA-256 {found}, expected {digest}')
    return path


def sources(work):
    """The NuttX and apps trees in `work`, extracted from the checked archives if they are not there."""
    nuttx, apps = work / 'nuttx-nuttx-12.10.0', work / 'nuttx-apps-nuttx-12.10.0'
    for name, tree in (('nuttx-12.10.0.tar.gz', nuttx), ('nuttx-apps-12.10.0.tar.gz', apps)):
        if not tree.exists():
            archive = fetch(SOURCE / name, *ARCHIVES[name])
            fresh = work / 'unpack'
            shutil.rmtree(fresh, ignore_errors=True)
            fresh.mkdir(parents=True)
            subprocess.run(['tar', '-xzf', archive, '-C', fresh], check=True)
            (fresh / tree.name).rename(tree)
            fresh.rmdir()
    return nuttx, apps


def littlefs(nuttx):
    """What NuttX's makefile would fetch, from the checked archive. After configuring: that cleans it away."""
    folder = nuttx / 'fs/littlefs'
    if not (folder / 'littlefs/lfs.c').exists():
        name = 'littlefs-v2.11.3.tar.gz'
        archive = fetch(SOURCE / name, *ARCHIVES[name])
        subprocess.run(['tar', '-xzf', archive, '-C', folder], check=True)
        shutil.rmtree(folder / 'littlefs', ignore_errors=True)
        (folder / 'littlefs-2.11.3').rename(folder / 'littlefs')
    marks = folder.parent / 'v2.11.3.tar.gz', folder / '.littlefsunpack', folder.parent / '.littlefsunpack'
    if not all(mark.exists() for mark in marks):
        for mark in marks:                              # make's targets "downloaded" and "unpacked", in this order
            mark.touch()


def openamp(nuttx):
    """Stage the archives and apply the patches listed by NuttX's own makefiles."""
    folder = nuttx / 'openamp'
    for name, (commit, digest) in OPENAMP.items():
        base = f'{name}-{commit}'
        archive = fetch(SOURCE / f'{base}.zip', None, digest)
        target = folder / f'{name}.zip'
        if (folder / name).is_dir() and target.is_file():
            continue
        shutil.rmtree(folder / name, ignore_errors=True)
        shutil.rmtree(folder / base, ignore_errors=True)
        with zipfile.ZipFile(archive) as source:
            source.extractall(folder)
        (folder / base).rename(folder / name)
        makefile = (folder / f'{name}.defs').read_text()
        for patch in re.findall(r'patch -p0 < ([\w.-]+)', makefile):
            subprocess.run(['patch', '-s', '-p0', '-i', patch], cwd=folder, check=True)
        shutil.copyfile(archive, target)


def stock_resource(stock, name, length):
    if stock.is_file() and zipfile.is_zipfile(stock):
        with zipfile.ZipFile(stock) as archive:
            matches = [entry for entry in archive.infolist() if entry.filename.rsplit('/', 1)[-1] == name]
            if len(matches) != 1 or matches[0].file_size != length:
                raise SystemExit(f'{stock}: expected one {name} of {length} bytes')
            return archive.read(matches[0])
    path = (stock if stock.is_dir() else stock.parent) / name
    if not path.is_file() or path.stat().st_size != length:
        raise SystemExit(f'{path}: expected resource of {length} bytes')
    return path.read_bytes()


def dsp_resources(files, stock, up):
    """Describe installed resources and stage the checked library files as data."""
    values = []
    for label, name, length in (('IMAGE', 'nuttx_audio.bin', 0x164ea0), ('SCRIPT', 'smf.json', 23510)):
        data = stock_resource(stock, name, length)
        checked = data[4:] if label == 'IMAGE' else data  # the installer fills the boot word
        values += [f'#define DSP_{label}_FILE_SIZE {length}u',
                   f'#define DSP_{label}_FILE_CRC 0x{zlib.crc32(checked):08x}u']
    up_package, up_spec = DSP_UP[up]
    for label, version, package, spec in (
        ('WAKEUP', '1.0.4.12', stock, DSP_WAKEUP),
        ('UP', up, STOCK.parent / up_package if up_package else stock, up_spec),
    ):
        name, length, expected = spec
        data = stock_resource(package, name, length)
        digest = hashlib.sha256(data).hexdigest()
        if digest != expected:
            raise SystemExit(f'{package}: {name} {version} SHA-256 {digest}, expected {expected}')
        files[f'dsp_{label.lower()}.bin'] = data
        values += [f'#define DSP_{label}_SIZE {length}u',
                   f'#define DSP_{label}_TEXT "{name} {version} {length} {digest[:8]}"']
    files['dsp_identity.h'] = ('\n'.join(values) + '\n').encode()


def bth_stream_resource(files, stock):
    script = stock_resource(stock, 'smf.json', 23510).decode()
    rows = re.findall(r'^\s*"0x18=\[6,0,0x90,([A-Za-z0-9_-]{1,8})\]"', script, re.M)
    if len(rows) != 1:
        raise SystemExit(f'{stock}: expected one CPU 6 SMF command 0x90 row for stream 0x18')
    files['bth_stream.h'] = f'#define BTH_STREAM_NAME "{rows[0]}"\n'.encode()


def environment(work):
    """PATH with kconfiglib's commands and a kconfig-tweak, and nothing in the output that depends on the day."""
    wheel = fetch(SOURCE / KCONFIGLIB[0].rsplit('/', 1)[1], *KCONFIGLIB)
    tools = TOOLS / 'bin'
    tools.mkdir(parents=True, exist_ok=True)
    for name in ('menuconfig', 'olddefconfig', 'savedefconfig', 'oldconfig', 'setconfig'):
        tool = tools / name
        tool.write_text(f'#!/bin/sh\nPYTHONPATH="{wheel}" exec "{sys.executable}" -c '
                        f'"import sys, {name}; sys.exit({name}.{"_main" if name == "menuconfig" else "main"}())" "$@"\n', encoding='utf-8')
        tool.chmod(0o755)
    tweak = tools / 'kconfig-tweak'                     # --file F --enable|--disable NAME is all NuttX uses
    tweak.write_text('#!/bin/sh\ngrep -v "^$4=" "$2" | grep -v "^# $4 is" > "$2.new"\n'
                     '[ "$3" = --enable ] && echo "$4=y" >> "$2.new"\nmv "$2.new" "$2"\n', encoding='utf-8')
    tweak.chmod(0o755)
    if not shutil.which('flock'):                       # macOS; NuttX locks libapps.a with it
        flock = tools / 'flock'
        flock.write_text('#!/bin/sh\nexec lockf -k "$@"\n', encoding='utf-8')
        flock.chmod(0o755)
    make = next((m for m in ('gmake', 'make') if shutil.which(m) and b'GNU Make 4' in
                 subprocess.run([m, '--version'], capture_output=True).stdout), None)
    if not make or not shutil.which('arm-none-eabi-gcc'):
        raise SystemExit('needs GNU make 4 and arm-none-eabi-gcc on the PATH')
    return make, dict(os.environ, PATH=f'{tools}:{os.environ["PATH"]}', HOSTCC='clang', MAKECMD=make,
                      GIT_CEILING_DIRECTORIES=str(work.parent), SOURCE_DATE_EPOCH='1748736000', LC_ALL='C')


# ---- our files in the work directory ----------------------------------------------------------------------


def put(path, data):
    """Write only what changed, so that make rebuilds only that."""
    if isinstance(data, str):
        data = data.encode()
    if not path.is_file() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return True
    return False


# What --no-link leaves out; board/no_link.c takes its place.
NO_LINK = ('rayneo_ble.c', 'rayneo_link.c', 'rayneo_ota.c', 'rayneo_update.c', 'rayneo_audio.c', 'rayneo_report.c', 'app_settings.c', 'bt.c', 'bt_bonds.c', 'bt_radio.S')
UPDATE_NEEDS = ('rayneo_link.c', 'power.c', 'storage.c', 'ota_stage.c', 'ota_receive.c')         # without one of them there is no rayneo_update.c


ALTERING = 'source', 'head', 'define', 'config', 'without', 'no_link', 'console'        # each makes another firmware than the sources are


def source_text(options):
    """What the image says it was made of: a commit, the files as they lay there, or something for a test."""
    return 'ALTERED' if any(getattr(options, name) for name in ALTERING) else options.exported or 'TREE'


def stage(work, nuttx, options):
    """board/chip and board/glasses beside NuttX, and every source of ours in the board's src directory."""
    for source in sorted(BOARD.rglob('*')):
        if source.is_file() and source.parent != BOARD and not source.name.startswith('.'):
            put(work / source.relative_to(BOARD), source.read_bytes())

    files, fragments = {}, {}
    for folder in (BSP, PORT):
        for path in folder.iterdir():
            if path.suffix in ('.c', '.h', '.S', '.config') and path != PORT / 'entry.S':      # that one is R7's, for the MPS3 board
                if path.name in files:
                    raise SystemExit(f'two files called {path.name}')
                files[path.name] = path.read_bytes()
    files['best1700_io.h'] = (ROOT / 'src/best1700_io.h').read_bytes()          # for R7's pages; rayneo_screen.c is behind it
    if options.dsp:
        dsp_resources(files, options.stock, options.dsp_up or '1.0.4.12')
    else:
        for name in DSP_FILES:
            files.pop(name, None)
    if options.bth:
        bth_stream_resource(files, options.stock)
    else:
        for name in BTH_FILES:
            files.pop(name, None)
        for name in ('bth.c', 'bth_link.c', 'bth_endpoints.c', 'bth_kws.c', 'bth_smf.c'):
            files.pop(name, None)
    for name in options.head:
        folder = 'nuttx' if (PORT / name).exists() or name.startswith(('rayneo', 'kris')) else 'bsp'
        files[name] = subprocess.run(['git', 'show', f'HEAD:./{folder}/{name}'], cwd=ROOT, check=True, capture_output=True).stdout
    without = [*options.without, *(NO_LINK if options.no_link else ())]
    for name in without:
        if Path(name).stem in ('boot', 'entry', 'boot_commit', 'input', 'rayneo_main', 'rayneo_screen'):
            raise SystemExit(f'{name} cannot be left out')
        if not files.pop(name, None) and name not in NO_LINK:
            raise SystemExit(f'--without {name}: no such file')
        files.pop(Path(name).stem + '.config', None)
    if not all(name in files for name in UPDATE_NEEDS):
        files.pop('rayneo_update.c', None)
    if options.no_link:
        files['no_link.c'] = (BOARD / 'no_link.c').read_bytes()
    for path in options.source:
        files[path.name] = path.read_bytes()
    for name in [name for name in files if name.endswith('.config')]:
        fragments[name] = files.pop(name).decode()
    for asset in ('text', 'digits', 'icons'):
        files[f'kris_{asset}.bin'] = (PORT / f'kris_assets/{asset}.bin').read_bytes()
    if 'bt_radio.S' in files:
        sys.path.insert(0, str(BSP))
        import bt_radio
        files['bt_radio.bin'] = bt_radio.extract(options.stock)
    files['rayneo_release.h'] = (f'#define RAYNEO_BLE_REVISION "{options.ble_revision}"\n#define RAYNEO_KRIS_LENS 1\n' + ''.join(
        f'#define BSP_{path.stem.upper()} 1\n' for path in sorted(BSP.glob('*.c')) if path.name in files)
        + ''.join(f'#define RAYNEO_{name.upper()} 1\n' for name in ('audio', 'report', 'update') if f'rayneo_{name}.c' in files)
        + ('#define APP_SETTINGS 1\n' if 'app_settings.c' in files else '')).encode()
    for part in re.findall(r'^  (BOOT_PART_\w+),', files['boot.h'].decode(), re.M):
        if not any(f'boot_alive({part})'.encode() in data for data in files.values()):
            raise SystemExit(f'no source calls boot_alive({part}): this image would reset itself after one watchdog period')
    make = [name for name in sorted(files) if name.endswith('.c')], [name for name in sorted(files) if name.endswith('.S')]
    files['sources.mk'] = f'CSRCS = {" ".join(make[0])}\nASRCS = {" ".join(make[1])}\n'.encode()

    folder = work / 'glasses/src'
    for path in folder.iterdir():
        if path.suffix in ('.c', '.h', '.S', '.bin') and path.name not in files:
            path.unlink()
            path.with_suffix('.o').unlink(missing_ok=True)
    for name, data in files.items():
        if put(folder / name, data):
            if name.endswith('.bin'):
                for assembly in make[1]:                # make does not see what .incbin takes in
                    (folder / assembly).with_suffix('.o').unlink(missing_ok=True)
            if name == 'dsp_link.c' and options.bth:
                (folder / 'bth_link.o').unlink(missing_ok=True)
            if name == 'smf.c' and options.bth:
                (folder / 'bth_smf.o').unlink(missing_ok=True)

    defines = [f'BOOT_ALLOW_CONFIRM={int(options.confirm)}', f'BOOT_ALLOW_RECOVERY={int(options.recovery)}', f'BOOT_TRIAL_SECONDS={options.trial_seconds}',
               f'BOOT_WATCHDOG_MS={options.watchdog_ms}', f'BOOT_ANALOG={int(not options.no_analog)}', f'BOOT_TEST_HOOKS={int(options.test_hooks)}',
               f'STORAGE_WRITES={int(options.nand_writes)}', f'CHARGE_WRITES={int(options.charge_writes)}', f'POWER_OFF={int(options.power_off)}',
               f'DEEP_SLEEP={int(options.deep_sleep)}', f'DEEP_SLEEP_TEST={int(options.sleep_test)}',
               *(['BSP_DSP=1', f'DSP_HOLD_SECONDS={options.dsp_hold}'] if options.dsp else
                 (['BSP_DSP=0'] if 'dsp.c' not in files else [])),
               f'BSP_DSP_TRIAL={int(options.dsp_trial)}',
               f'BSP_BTH={int(options.bth)}',
               *([] if options.no_link else [f'LENS_MOTION={MOTION[options.motion]}', f'LENS_REVISION={options.lens_revision}']),
               f'BUILD_SOURCE={source_text(options)}', f'BUILD_NUMBER={options.ble_revision}', *options.define]
    if put(work / 'glasses/scripts/profile.mk', f'PROFILE = {" ".join("-D" + d for d in defines)}\n'):
        for path in folder.glob('*.o'):                 # other objects do not see these
            path.unlink()
        (work / 'glasses/scripts/glasses.ld.tmp').unlink(missing_ok=True)

    config = (BOARD / 'glasses/configs/rayneo/defconfig').read_text(encoding='utf-8')
    config += (BOARD / f'glasses/configs/rayneo/{"console" if options.console else "log"}.config').read_text(encoding='utf-8')
    config += f'CONFIG_HOST_{"MACOS" if sys.platform == "darwin" else "LINUX"}=y\n'
    if sys.platform == 'darwin':
        config += '# CONFIG_HOST_LINUX is not set\n'
    config += ''.join(fragments.values())
    if options.dsp:
        config += (PORT / 'dsp.defconfig').read_text()
    if b'nuttx/wireless/bluetooth' in files.get('rayneo_ble.c', b''):   # R7's host on top of NuttX's Bluetooth stack
        config += (PORT / 'ble.defconfig').read_text(encoding='utf-8').replace('"RayNeo Lab AP"', '"RayNeo Kris"')
        att = nuttx / 'wireless/bluetooth/bt_att.c'
        # The emulator's controller takes 27-byte ACL packets: advertise the MTU that fits.
        replace_once(att, '  maxmtu = bt_buf_tailroom(buf) + 1;', '  maxmtu = MIN(bt_buf_tailroom(buf) + 1, 23);')
        # 12.10.0 hands the handle of a Write Command to the service as if it were data.
        replace_once(att, '  return att_write_rsp(conn, 0, 0, handle, 0, data->data, data->len);',
                     '  bt_buf_consume(data, sizeof(*req));\n'
                     '  return att_write_rsp(conn, 0, 0, handle, 0, data->data, data->len);')
    if options.deep_sleep:                              # docs/hw/power.md section 6: no tick, an alarm on the slow timer
        config += 'CONFIG_SCHED_TICKLESS=y\nCONFIG_SCHED_TICKLESS_ALARM=y\nCONFIG_SCHED_TICKLESS_TICK_ARGUMENT=y\nCONFIG_SCHED_TICKLESS_LIMIT_MAX_SLEEP=y\nCONFIG_USEC_PER_TICK=1000\n'
    config += ''.join(line + '\n' for line in options.config)
    chosen = {}
    for line in config.splitlines():                    # the last word counts
        name = re.match(r'(?:# )?(CONFIG_\w+)', line)
        if name:
            chosen[name[1]] = line
    put(work / 'glasses/configs/rayneo/defconfig', '\n'.join(chosen.values()) + '\n')
    for name in ('log.config', 'console.config'):
        (work / 'glasses/configs/rayneo' / name).unlink(missing_ok=True)


def configure(work, nuttx, apps, make, env):
    wanted = (work / 'glasses/configs/rayneo/defconfig').read_text(encoding='utf-8')
    done = work / 'configured'
    if (nuttx / '.config').exists() and done.exists() and done.read_text(encoding='utf-8') == wanted:
        return
    done.unlink(missing_ok=True)
    (apps / 'libapps.a').unlink(missing_ok=True)        # perhaps with a shell from another configuration
    subprocess.run(['bash', 'tools/configure.sh', '-E' if (nuttx / '.config').exists() else '-e', '-a',
                    os.path.relpath(apps, nuttx), '../glasses/configs/rayneo'], cwd=nuttx, env=env, check=True)
    config = (nuttx / '.config').read_text(encoding='utf-8').splitlines()
    ignored = [line for line in wanted.splitlines() if line not in config and
               not (line.endswith(' is not set') and not any(have.startswith(line[2:].split()[0] + '=') for have in config))]
    if ignored:                                         # Kconfig drops what it does not know or cannot have
        raise SystemExit('NuttX does not take these options:\n  ' + '\n  '.join(ignored))
    done.write_text(wanted, encoding='utf-8')


# ---- build ------------------------------------------------------------------------------------------------


def parse(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out', type=Path, default=ROOT / 'build/ap-nuttx', help='new directory for the result')
    parser.add_argument('--workdir', default=WORK, type=Path, help='disposable NuttX trees; kept for the next build')
    parser.add_argument('--jobs', type=int, default=6)
    parser.add_argument('--stock', type=Path, default=STOCK, help='stock 1.0.4.12 package, for the radio program')
    parser.add_argument('--nand-writes', action='store_true', help='the image can stage an update on NAND')
    parser.add_argument('--confirm', action='store_true', help='the image can confirm itself, and does not end by itself')
    parser.add_argument('--recovery', action='store_true', help='the image can ask for the recovery or for a rollback')
    parser.add_argument('--charge-writes', action='store_true', help='the image charges; needs --confirm')
    parser.add_argument('--power-off', action='store_true', help='the image can switch the glasses off')
    parser.add_argument('--commit', action='store_true', help='all five: an image that stays')
    parser.add_argument('--lens-revision', type=int, choices=REVISIONS, help='what the lens page says it can: 105, or 107 with the '
                                                                          'microphone\'s two channels. The app goes by this number')
    parser.add_argument('--motion', action='store_true', help='tell the phone that the lens plays slides, focus ring and voice line itself. Firmware 107 '
                                                              'on the glasses does not, so our app has not used them there yet')
    parser.add_argument('--no-analog', action='store_true', help='leave the analog supply and the radio\'s trims as the second stage made them, not as the '
                                                                 'stock has them: for comparison, not for the glasses')
    parser.add_argument('--dsp', action='store_true', help='qualify the audio DSP with the trial ladder, then use it on demand')
    parser.add_argument('--dsp-trial', action='store_true', help='with --dsp: run the DSP ladder, stop and mono capture on request')
    parser.add_argument('--dsp-hold', metavar='SECONDS', type=int, help='idle DSP hold (default 5; 0 stops at once; -1 holds indefinitely)')
    parser.add_argument('--bth', action='store_true', help='with --dsp: the AP side for the Bluetooth-host core (it owns I2C bus 1, the '
                                                           'motion sensor and its share of the codec gate); not with --deep-sleep')
    parser.add_argument('--dsp-up', choices=DSP_UP, help='up library package version (default: 1.0.4.12 from --stock)')
    parser.add_argument('--deep-sleep', action='store_true', help='no tick, and the processor sleeps the stock\'s way when nothing holds it '
                        '(docs/hw/power.md section 6). Not yet seen on the glasses')
    parser.add_argument('--sleep-test', action='store_true', help='with --deep-sleep: the first deep sleep has only the watchdog and a 30 s '
                        'timer as wake-up, and the record says which ended it (docs/hw/power.md, first test on the glasses)')
    parser.add_argument('--trial-seconds', type=int, default=300, help='a trial resets after this time')
    parser.add_argument('--watchdog-ms', type=int, default=8000)
    parser.add_argument('--test-hooks', action='store_true', help='fail on request, for the emulator')
    parser.add_argument('--console', action='store_true', help='NuttX shell on UART0 instead of log output only')
    parser.add_argument('--ble-revision', type=int, default=201, help='build number: the phone sees the name KRIS-NUTTX/<number>, the image says BUILD=<number>. '
                        '201 to 299 for images meant for the glasses, one more for each; 1 to 99 only for the emulator. The other route\'s firmware has 101 to 108')
    parser.add_argument('--without', action='append', default=[], metavar='FILE', help='leave out a file of bsp/ or nuttx/ that does not '
                        'compile yet, e.g. audio.c; may be given more than once')
    parser.add_argument('--head', action='append', default=[], metavar='FILE', help='take the committed version of this file')
    parser.add_argument('--no-link', action='store_true', help='without Bluetooth: ' + ', '.join(NO_LINK))
    parser.add_argument('--compile', action='append', default=[], metavar='FILE', help='compile only this file with the firmware\'s flags and '
                        'stop. Needs no lock')
    parser.add_argument('--source', type=Path, action='append', default=[], help='one more C file (tests)')
    parser.add_argument('--config', action='append', default=[], help='one more CONFIG_ line (tests)')
    parser.add_argument('--define', action='append', default=[], help='one more macro for our sources (tests)')
    parser.add_argument('--configure-only', action='store_true', help='stop before compiling')
    parser.add_argument('--release', metavar='COMMIT', help='build what this commit holds and nothing else; --workdir must be empty or new')
    parser.add_argument('--exported', help=argparse.SUPPRESS)      # set by release()
    parser.add_argument('--ble', action='store_true', help=argparse.SUPPRESS)       # R7's options: there is one product now
    parser.add_argument('--kris', action='store_true', help=argparse.SUPPRESS)
    options = parser.parse_args(arguments)
    if options.commit:
        options.nand_writes = options.confirm = options.recovery = options.charge_writes = options.power_off = True
    if options.dsp_trial and options.confirm:
        parser.error('--dsp-trial cannot be used with --confirm')
    if options.dsp and (options.no_analog or any(getattr(options, name.lower().replace('-', '_')) for name in SWITCHES)):
        parser.error('--dsp needs the write-free trial profile with the PSRAM start test')
    if options.dsp_trial and not options.dsp:
        parser.error('--dsp-trial needs --dsp')
    if options.dsp_trial and options.bth:
        parser.error('--dsp-trial cannot be used with --bth')
    if options.bth and not options.dsp:
        parser.error('--bth needs --dsp')
    if options.bth and options.deep_sleep:
        parser.error('--bth is not for --deep-sleep: the first runs with that core keep the AP in light sleep')
    if options.dsp_up and not options.dsp:
        parser.error('--dsp-up needs --dsp')
    if options.dsp_hold is not None and (not options.dsp or not -1 <= options.dsp_hold <= 2147483):
        parser.error('--dsp-hold needs --dsp and a value from -1 to 2147483 seconds')
    if options.dsp_hold is None:
        options.dsp_hold = 5
    if options.lens_revision is None:
        if options.dsp:         # no silent change of what the app is told: whoever builds a DSP trial chooses
            parser.error('--dsp needs --lens-revision: 107 if the app is to ask for two channels, 105 for one')
        options.lens_revision = REVISIONS[0]
    if options.sleep_test and not options.deep_sleep:
        parser.error('--sleep-test needs --deep-sleep')
    if options.charge_writes and not options.confirm:
        parser.error('--charge-writes needs --confirm: a trial image charges only when it is stuck, and without a switch')
    if not (1 <= options.ble_revision <= 99 or 201 <= options.ble_revision <= 299):
        parser.error('--ble-revision: 201 to 299 for the glasses, 1 to 99 for the emulator')
    if options.release:
        for name in (*ALTERING, 'compile', 'configure_only', 'exported'):
            if getattr(options, name):
                parser.error(f'--release and --{name.replace("_", "-")} exclude each other')
        if options.workdir.exists() and any(options.workdir.iterdir()):
            parser.error(f'--release needs an empty work directory: {options.workdir}')
    if options.out.exists() and not options.configure_only and not options.compile:
        parser.error(f'choose a new output directory: {options.out}')
    return options


def release(options, arguments):
    """The same build by the commit's own build_nuttx.py, in a place where nothing else is."""
    commit = subprocess.run(['git', 'rev-parse', '--verify', options.release + '^{commit}'], cwd=ROOT, check=True, capture_output=True, text=True).stdout.strip()
    export = options.workdir.resolve() / 'export'
    export.mkdir(parents=True)
    archive = subprocess.run(['git', 'archive', commit, ROOT.name], cwd=ROOT.parent, check=True, capture_output=True).stdout
    subprocess.run(['tar', '-x', '-C', export], input=archive, check=True)
    tree = export / ROOT.name
    (tree / 'build').mkdir()
    (tree / 'build/nuttx-sources').symlink_to(SOURCE)   # archives, checked by their digests
    at = next(i for i, word in enumerate(arguments) if word.startswith('--release'))
    rest = arguments[:at] + arguments[at + 1 + ('=' not in arguments[at]):]
    subprocess.run([sys.executable, '-B', tree / 'build_nuttx.py', *rest, '--exported', commit, '--workdir', export.parent / 'nuttx', '--out', options.out.resolve(),
                    '--stock', options.stock.resolve()], check=True)


def build(options):
    work, out = options.workdir.resolve(), options.out.resolve()
    nuttx, apps = sources(work)
    make, env = environment(work)
    stage(work, nuttx, options)
    configure(work, nuttx, apps, make, env)
    littlefs(nuttx)
    if options.dsp:
        openamp(nuttx)
        # Create ACK and destroy use the same send function. D1 has a
        # deadline and never waits for the peer to return a TX buffer.
        replace_once(nuttx / 'openamp/open-amp/lib/rpmsg/rpmsg.c',
                     '&ns_msg, sizeof(ns_msg), true);', '&ns_msg, sizeof(ns_msg), false);')
    if options.configure_only:
        return None
    if options.compile:
        subprocess.run([make, 'HOSTCC=clang', 'context'], cwd=nuttx, env=env, check=True, stdout=subprocess.DEVNULL)
        source = work / 'glasses/src'
        for name in options.compile:
            (source / name).with_suffix('.o').unlink(missing_ok=True)
            subprocess.run([make, f'TOPDIR={nuttx}', str(Path(name).with_suffix('.o'))], cwd=nuttx / 'arch/arm/src/board', env=env, check=True)
            subprocess.run(['arm-none-eabi-size', (source / name).with_suffix('.o')], check=True)
        return None
    if not (apps / 'libapps.a').exists():               # NuttX links it, but makes it only if some app is configured
        (apps / 'libapps.a').write_bytes(b'!<arch>\n')
    # NuttX's apps build adds each directory's objects to libapps.a from parallel sub-makes, so the member order was whichever finished first,
    # and the order of the linker's long-branch stubs follows it (two builds of one tree differed in 6 bytes, 2026-12-11; found by the SDK
    # session). A serial make of the library first: the order is the apps list's. The parallel make then finds the objects and archives nothing.
    subprocess.run([make, 'HOSTCC=clang', 'context'], cwd=nuttx, env=env, check=True, stdout=subprocess.DEVNULL)
    subprocess.run([make, '-j1', 'HOSTCC=clang', 'staging/libapps.a'], cwd=nuttx, env=env, check=True)
    subprocess.run([make, f'-j{options.jobs}', 'HOSTCC=clang'], cwd=nuttx, env=env, check=True)
    members = [name.split('.', 1)[0] for name in subprocess.run(['arm-none-eabi-ar', 't', 'staging/libapps.a'], cwd=nuttx, env=env, check=True,
                                                                capture_output=True, text=True).stdout.split()]
    if members != ['dummy', 'dd_main']:                 # a third apps directory, or the race back: stop rather than build other bytes
        sys.exit(f'libapps.a holds {members}, not dummy then dd_main: see the comment above this check in build_nuttx.py')
    raw = (nuttx / 'nuttx.bin').read_bytes()
    raw += bytes(-len(raw) % 4) + struct.pack('<II', 0xbe57341d, 0x30190000)
    profile = check_image(raw)
    wanted = {name for name in SWITCHES if getattr(options, name.lower().replace('-', '_'))}
    if switches(profile) != wanted:
        raise SystemExit(f'asked for {sorted(wanted) or "a trial"}, the image says {profile["PROFILE"]}')
    if 'ANALOG' not in profile or (profile['ANALOG'] == '0') != options.no_analog:
        raise SystemExit(f'the image says ANALOG={profile.get("ANALOG")}')
    if profile.get('BUILD') != str(options.ble_revision):
        raise SystemExit(f'the image says BUILD={profile.get("BUILD")}, not {options.ble_revision}')
    if profile.get('SOURCE') != source_text(options):
        raise SystemExit(f'the image says SOURCE={profile.get("SOURCE")}, not {source_text(options)}')
    says, asked = (profile.get('LENS'), profile.get('MOTION')), (None, None) if options.no_link else (str(options.lens_revision), MOTION[options.motion])
    if says != asked:
        raise SystemExit(f'asked for LENS and MOTION {asked}, the image says {says}')
    sleep = ('DEEP' + '-TEST' * options.sleep_test) if options.deep_sleep else None
    if profile.get('SLEEP') != sleep:
        raise SystemExit(f'asked for SLEEP={sleep}, the image says SLEEP={profile.get("SLEEP")}')
    if profile.get('DSP') != ('1' if options.dsp else None):
        raise SystemExit(f'unexpected DSP profile: {profile.get("DSP")}')
    if profile.get('DSP_TRIAL') != ('1' if options.dsp_trial else None):
        raise SystemExit(f'unexpected DSP_TRIAL profile: {profile.get("DSP_TRIAL")}')
    if profile.get('BTH') != ('1' if options.bth else None):
        raise SystemExit(f'unexpected BTH profile: {profile.get("BTH")}')
    if options.dsp and profile.get('DSP_HOLD') != str(options.dsp_hold):
        raise SystemExit(f'unexpected DSP_HOLD: {profile.get("DSP_HOLD")}')
    out.mkdir(parents=True)
    shutil.copyfile(nuttx / 'nuttx', out / 'ap-nuttx.elf')
    shutil.copyfile(nuttx / 'nuttx.map', out / 'ap-nuttx.map')
    shutil.copyfile(nuttx / '.config', out / 'nuttx.config')
    write_sim_image(out, raw)
    name = 'nuttx_ap-' + profile['PROFILE'].lower().lstrip('+').replace(' ', '-') + (f'-lens{options.lens_revision}' if options.lens_revision != REVISIONS[0] else '') + ('-motion' if options.motion else '') + ('-no-analog' if options.no_analog else '') + ('-deep-sleep' if options.deep_sleep else '') + ('-sleep-test' if options.sleep_test else '') + '.bin'
    if options.dsp:
        name = name.removesuffix('.bin') + '-dsp.bin'
    if options.dsp_trial:
        name = name.removesuffix('.bin') + '-trial.bin'
    if options.bth:
        name = name.removesuffix('.bin') + '-bth.bin'
    (out / name).write_bytes(raw)                       # the same image under a name that says what it may do
    print(f'{out / name}\nPROFILE={profile["PROFILE"]}  WATCHDOG={profile["WATCHDOG"]}  LENS={profile.get("LENS")}  MOTION={profile.get("MOTION")}  ANALOG={profile["ANALOG"]}  BUILD={profile["BUILD"]}  SLEEP={profile.get("SLEEP", "LIGHT")}  SOURCE={profile["SOURCE"]}'
          + ('  DSP=1' if options.dsp else '') + ('  DSP_TRIAL=1' if options.dsp_trial else '')
          + ('  BTH=1' if options.bth else ''))
    return out


if __name__ == '__main__':
    given = parse()
    release(given, sys.argv[1:]) if given.release else build(given)
