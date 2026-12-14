"""Build the font files StrixOS 1.0.4.12 opens from the original open-source families.

Run in the companion venv, once, with the OTA folder and a new output directory:
    .local/companion/bin/python scripts/open-fonts.py /path/to/OTA .local/fonts
Source files are pinned (google/fonts commit, Iosevka release), checked against SHA-256
and cached in .local/font-cache. Variable fonts are cut to the weight a file name implies
and subset with mac-fonts.py's coverage. pixel_monospaced_latin_sub.ttf has no known
open original, so it stays the mac-fonts.py substitute (macOS Arial).
"""
import argparse
import hashlib
import io
from pathlib import Path
import runpy
import shutil
import tempfile
from urllib.parse import quote
from urllib.request import Request, urlopen
import zipfile

from fontTools.ttLib import TTFont
from fontTools.varLib import instancer


SCRIPTS = Path(__file__).resolve().parent
MAC = runpy.run_path(str(SCRIPTS / 'mac-fonts.py'))
GOOGLE = 'https://raw.githubusercontent.com/google/fonts/3e6a55cf5c3a745ae5a90fef4229e9bcb8f1352a/'
IOSEVKA = 'https://github.com/be5invis/Iosevka/releases/download/v34.9.2/PkgTTF-Unhinted-IosevkaTerm-34.9.2.zip'
# Cached file: (google/fonts folder, or (release zip, member)), SHA-256 of the font file.
SOURCES = {
    'NotoSansSC[wght].ttf': ('ofl/notosanssc', 'a3041811a78c361b1de50f953c805e0244951c21c5bd412f7232ef0d899af0da'),
    'NotoSansKR[wght].ttf': ('ofl/notosanskr', '194018e6b2b293a7964f037b25c0249ce1418bc9ab3c971060a03aa57861e252'),
    'RobotoCondensed[wght].ttf': ('ofl/robotocondensed', 'dace262afcee68a5276f200d8026c57221735c0118ab5fda8c2c0d3dc409a8d0'),
    'Vazirmatn[wght].ttf': ('ofl/vazirmatn', '696249a2c74b39ffdef55de4df2809c5b639d3ff80d618d8160a095d2fd49dca'),
    'NotoSansBengali[wdth,wght].ttf': ('ofl/notosansbengali', 'dcd42978094e584a849c84a51450eeac40c8826057d566ea6d4b9627a403a05a'),
    'NotoSansDevanagari[wdth,wght].ttf': ('ofl/notosansdevanagari', '14ec4af41f27482216d1c2229f417ff9b1425e1babb014e57d1d40d03229853e'),
    'NotoSansGeorgian[wdth,wght].ttf': ('ofl/notosansgeorgian', 'dc591156f36842d38996c4a7a17fee9bb58e45da3e2cac7a31b7d33de700adb9'),
    'NotoSansHebrew[wdth,wght].ttf': ('ofl/notosanshebrew', '7ef36a2c3593758cdb622e1bdef4f84523e92fbc3ccc667438dd80ff54c2de88'),
    'NotoSansKhmer[wdth,wght].ttf': ('ofl/notosanskhmer', 'f37a8431a0c5d5ed2f81a767417546aca576a81fb7eff9c924d46aecf828f2ca'),
    'NotoSansLao[wdth,wght].ttf': ('ofl/notosanslao', '9608b94603a82d09a8038946f9775242f99e3b3459b7f1e4d5b335b578cd7ab3'),
    'NotoSansMyanmar[wdth,wght].ttf': ('ofl/notosansmyanmar', '7abbbfbe2514105d7ce94937aee3feb2ba89b73a256c8b77b5866bd9b83e32ec'),
    'NotoSansTamil[wdth,wght].ttf': ('ofl/notosanstamil', 'aa3a9b321f4b0bb2c40203ffbde9af89713227866e0e13f76e5b9eeea727cf88'),
    'NotoSansTelugu[wdth,wght].ttf': ('ofl/notosanstelugu', 'e618af7bf999df192ed4f388eba2e563f2b5015034e9cbb317b5bd793bd7334d'),
    'NotoSansThaiLooped[wdth,wght].ttf': ('ofl/notosansthailooped', 'a6d220ea215bc2c4bfcd5c5efc4103e20302443f87f6dca7a9ce733a11f2cfbd'),
    'IosevkaTerm-Regular.ttf': ((IOSEVKA, 'IosevkaTerm-Regular.ttf'), '2a10db4b51673b5775f01baddd62ea80434b0db6b01e66049f57215d537a9925'),
}
# Glasses file: (cached source, axis values). Axes left out are pinned to their
# defaults; None keeps a variable font variable, as the KR file name says "VF".
TARGETS = {
    # Noto Sans CJK is Google's build of Source Han Sans: same outlines and metrics.
    'SourceHanSansCN_Regular.ttf': ('NotoSansSC[wght].ttf', {'wght': 400}),
    'sh_sans_cn_reg_sub.ttf': ('NotoSansSC[wght].ttf', {'wght': 400}),
    'SourceHanSansKRVF.ttf': ('NotoSansKR[wght].ttf', None),
    'RobotoCondensed-Light.ttf': ('RobotoCondensed[wght].ttf', {'wght': 300}),
    'roboto_condensed_reg_en_sub.ttf': ('RobotoCondensed[wght].ttf', {'wght': 400}),
    'iosevka_term_reg_en_sub.ttf': ('IosevkaTerm-Regular.ttf', {}),
    'Vazirmatn_Regular_sub.ttf': ('Vazirmatn[wght].ttf', {'wght': 400}),
}
for script in ('Bengali', 'Devanagari', 'Georgian', 'Hebrew', 'Khmer', 'Lao', 'Myanmar', 'Tamil', 'Telugu', 'ThaiLooped'):
    TARGETS[f'Noto{script}_safe_sub.ttf'] = (f'NotoSans{script}[wdth,wght].ttf', {'wght': 400})
SUBSTITUTES = {'pixel_monospaced_latin_sub.ttf'}


class RemoteFile(io.RawIOBase):
    """Seekable view of a URL, so zipfile fetches one member, not the whole archive."""

    def __init__(self, url):
        with urlopen(Request(url, headers={'Range': 'bytes=0-0'}), timeout=60) as response:
            if response.status != 206: raise OSError(f'{url}: no range support')
            self.url = response.geturl()  # signed download location after redirects
            self.size = int(response.headers['Content-Range'].rsplit('/', 1)[1])
        self.position = 0

    def readable(self): return True
    def seekable(self): return True
    def tell(self): return self.position

    def seek(self, offset, whence=io.SEEK_SET):
        self.position = (offset, self.position + offset, self.size + offset)[whence]
        return self.position

    def readinto(self, buffer):
        end = min(self.size, self.position + len(buffer))
        if end <= self.position: return 0
        request = Request(self.url, headers={'Range': f'bytes={self.position}-{end - 1}'})
        with urlopen(request, timeout=300) as response:
            data = response.read()
        if response.status != 206 or len(data) != end - self.position: raise OSError(f'{self.url}: short range read')
        buffer[:len(data)] = data
        self.position = end
        return len(data)


def fetch(name, cache):
    origin, digest = SOURCES[name]
    path = cache / name
    if not path.is_file():
        if isinstance(origin, tuple):
            url, member = origin
            with zipfile.ZipFile(RemoteFile(url)) as archive: data = archive.read(member)
        else:
            with urlopen(GOOGLE + origin + '/' + quote(name), timeout=300) as response: data = response.read()
        if hashlib.sha256(data).hexdigest() != digest: raise ValueError(f'{name}: downloaded file has the wrong SHA-256')
        cache.mkdir(parents=True, exist_ok=True)
        partial = path.with_name(name + '.part')
        partial.write_bytes(data); partial.rename(path)
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest: raise ValueError(f'{path}: wrong SHA-256; delete it to download again')
    return data


def open_font(data, location, coverage):
    with TTFont(io.BytesIO(data)) as font:
        # Subset first: instancing the whole CJK family would take minutes.
        MAC['subset_font'](font, coverage)
        if location is not None:
            axes = {axis.axisTag: axis.defaultValue for axis in font['fvar'].axes} if 'fvar' in font else {}
            if set(location) - set(axes): raise ValueError(f'unknown axes {location}')
            if axes: instancer.instantiateVariableFont(font, {**axes, **location}, inplace=True, static=True,
                                                       updateFontNames=True)
        if 'glyf' not in font or (location is not None) == ('fvar' in font):
            raise ValueError('expected TrueType outlines with the requested variation')
        stream = io.BytesIO(); font.save(stream)
        return stream.getvalue()


def build(ota, destination, cache):
    if destination.exists(): raise FileExistsError(destination)
    plan = MAC['font_coverage'](ota)
    missing = set(plan) - set(TARGETS) - SUBSTITUTES
    if missing: raise ValueError('no open source known for ' + ', '.join(sorted(missing)))
    destination.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(dir=destination.parent))
    built = {}
    try:
        for name, coverage in plan.items():
            if name in SUBSTITUTES:
                origin, data = 'macOS ' + MAC['mac_donor'](name, coverage), MAC['mac_substitute'](name, coverage)
            else:
                origin, location = TARGETS[name]
                key = origin, None if location is None else tuple(sorted(location.items())), coverage
                if key not in built: built[key] = open_font(fetch(origin, cache), location, coverage)
                data = built[key]
            (stage / name).write_bytes(data)
            print(f'{name}: {len(data)} bytes from {origin} {"" if name in SUBSTITUTES else TARGETS[name][1]}')
        # The AP mounts a fixed-size LittleFS for these files; fail here, not at boot.
        nand = runpy.run_path(str(SCRIPTS / 'nand-resources.py'))
        with tempfile.TemporaryDirectory() as scratch:
            nand['font_partition']((ota / 'nuttx_ap.bin').read_bytes(), stage, Path(scratch) / 'fonts.lfs')
        stage.rename(destination)
    finally:
        if stage.exists(): shutil.rmtree(stage)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('ota', type=Path); parser.add_argument('destination', type=Path)
    parser.add_argument('--cache', type=Path, default=SCRIPTS.parent / '.local/font-cache', help='download cache')
    args = parser.parse_args(); build(args.ota, args.destination, args.cache)
