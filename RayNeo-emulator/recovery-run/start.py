"""Build a start image: glasses with firmware 1.0.4.12 installed, the 1.0.7.22 recovery, and a chosen backup / staged package."""

import importlib.util
import os
import zipfile
from pathlib import Path

import flashimage as fi

R = Path(os.environ.get('RAYNEO_ROOT', Path(__file__).resolve().parents[3]))
PACKAGE = R / 'lens-native/firmware/build/rayneo-io-glassly-cfw-1.0.4.12-r107.ota.zip'


def extracted():
    """The installed firmware's package as a folder: RAYNEO_OTA, or revision 107 unpacked once into .local (not in git)."""
    if 'RAYNEO_OTA' in os.environ:
        return Path(os.environ['RAYNEO_OTA'])
    folder = Path(__file__).resolve().parent.parent / '.local/recovery-run/r107'
    if not (folder / 'OtaFileInfo.json').is_file():
        with zipfile.ZipFile(PACKAGE) as archive:
            archive.extractall(folder)
    return folder


STOCK = extracted()
RECOVERY = {'1.0.7.22': R / '.local/rayneo-ota/downloads/Strix-OS-1.0.7.22-original/nuttx_ota.bin',
            '1.0.7.15': R / '.local/rayneo-ota/reference-1.0.7.15/nuttx_ota.bin'}


def factory():
    spec = importlib.util.spec_from_file_location('boot_ap', Path(__file__).resolve().parent.parent / 'scripts/boot-ap.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return bytes(module.virtual_factory_record())


def data_partition():
    """The AP's NOR /data file system, empty (as scripts/nand-resources.py makes it)."""
    from littlefs import LittleFS
    fs = LittleFS(block_size=8192, block_count=48, read_size=2048, prog_size=512, cache_size=2048, lookahead_size=8, mount=False)
    fs.format()
    return bytes(fs.context.buffer)


def base(out, recovery='1.0.7.22', backup='full', staged=None, bth_calibration=True, installed=None):
    """backup: 'full', None (file system there, no files) or files; staged: files for /mnt/nand_data/ota;
    installed: another AP image in place of the package's, already confirmed."""
    out = Path(out)
    out.mkdir(parents=True)
    nor, bth = fi.install_nor(STOCK, RECOVERY[recovery].read_bytes(), factory(), bth_calibration)
    if installed is not None:
        nor[fi.AP:fi.AP + fi.AP_SIZE] = fi.MAGIC + installed[4:] + b'\xff' * (fi.AP_SIZE - len(installed))
    data = data_partition()
    nor[0xbb0000:0xbb0000 + len(data)] = data
    pages = {}
    resources = {r['BurnPath']: (STOCK / r['Name']).read_bytes() for r in fi.rows(STOCK, modes=(3,))}
    fi.write_files(pages, 'nand_font', {'marker.txt': b'fonts'})
    fi.write_files(pages, 'nand_resource_a', resources)
    fi.write_files(pages, 'nand_resource_b', resources)
    fi.write_files(pages, 'nand_ota', fi.package(STOCK) if backup == 'full' else backup or {})
    fi.write_files(pages, 'nand_data', {f'ota/{k}': v for k, v in (staged or {}).items()} or {'marker.txt': b'data'})
    (out / 'nor.bin').write_bytes(nor)
    (out / 'bth-nor.bin').write_bytes(bth)
    fi.save_nand(out / 'nand.dat', pages)
    return out


if __name__ == '__main__':
    import sys
    base(sys.argv[1])
