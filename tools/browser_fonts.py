"""Cut the bundled DejaVu faces down to SOS2's character set with HarfBuzz."""
import fcntl
import hashlib
import os
from pathlib import Path
import subprocess

from build_native_render import RECORDS, prepare
from native_sources import digest

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / 'build/native-webkit/fonts/subset-latin'
SUBSETTER = ROOT / 'build/host/font-subset'


# English text: Latin with Latin-1 and Extended-A, the spacing modifiers and
# combining marks, and Greek for its letters in formulas; then punctuation,
# super- and subscripts, currency, letterlike symbols, number forms, arrows,
# mathematical operators, technical symbols, enclosed alphanumerics, box
# drawing, blocks, shapes, miscellaneous symbols, dingbats, the Latin
# ligatures and the replacement character.
LATIN = ((0x20, 0x7e), (0xa0, 0x17f), (0x2b0, 0x3ff), (0x2000, 0x23ff), (0x2460, 0x27bf),
         (0xfb00, 0xfb06), (0xfffd, 0xfffd))


def subsetter():
    """The host subsetter, built again when its source or HarfBuzz's changes."""
    record = next(x for x in RECORDS if x['name'] == 'harfbuzz')
    harfbuzz = prepare(record) / 'src'
    source = ROOT / 'tools/font_subset.cc'
    signature = hashlib.sha256((record['sha256'] + digest(source)).encode()).hexdigest()
    stamp = SUBSETTER.with_suffix('.sos2')
    if SUBSETTER.is_file() and stamp.is_file() and stamp.read_text().strip() == signature:
        return SUBSETTER
    SUBSETTER.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O2', '-DNDEBUG', '-DHB_NO_MT',
                    '-I', str(harfbuzz), str(harfbuzz / 'harfbuzz-subset.cc'), str(source),
                    '-o', str(SUBSETTER)], check=True)
    stamp.write_text(signature + '\n')
    return SUBSETTER


def subset(path, tool):
    points = ''.join(f'{point:x}\n' for first, last in LATIN for point in range(first, last + 1))
    signature = hashlib.sha256((digest(path) + points + digest(tool)).encode()).hexdigest()
    output, stamp = CACHE / path.name, CACHE / (path.name + '.sos2')
    if output.is_file() and stamp.is_file() and stamp.read_text().strip() == signature:
        return output
    listing = CACHE / (path.name + '.codepoints')
    listing.write_text(points)
    subprocess.run([str(tool), str(path), str(listing), str(output)], check=True)
    stamp.write_text(signature + '\n')
    return output


def resources():
    fonts = prepare(next(x for x in RECORDS if x['name'] == 'fonts'))
    files = {'/fonts/LICENSE': fonts / 'LICENSE'}
    # All architectures share the host tool and font files. Finish writing
    # them before another build checks the stamps and uses the same files.
    CACHE.mkdir(parents=True, exist_ok=True)
    with (CACHE / '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        tool = subsetter()
        # WebKit slants these upright faces for italics.
        for family in ('DejaVuSans', 'DejaVuSerif', 'DejaVuSansMono'):
            for style in ('', '-Bold'):
                name = family + style + '.ttf'
                files['/fonts/' + name] = subset(fonts / 'ttf' / name, tool)
    return files
