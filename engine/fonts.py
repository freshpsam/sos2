"""The browser's fonts: DejaVu, cut down to SOS2's character set with HarfBuzz. Every
architecture uses the same files."""
import hashlib
import os
import subprocess

from engine import sources
from engine.arch import SHARED
from engine.steps import locked
from tools.host import digest

# English text: Latin with Latin-1 and Extended-A, the spacing modifiers and
# combining marks, and Greek for its letters in formulas; then punctuation,
# super- and subscripts, currency, letterlike symbols, number forms, arrows,
# mathematical operators, technical symbols, enclosed alphanumerics, box
# drawing, blocks, shapes, miscellaneous symbols, dingbats, the Latin
# ligatures and the replacement character.
CHARACTERS = ((0x20, 0x7e), (0xa0, 0x17f), (0x2b0, 0x3ff), (0x2000, 0x23ff), (0x2460, 0x27bf),
              (0xfb00, 0xfb06), (0xfffd, 0xfffd))


def build():
    """Cut the fonts where anything they come from changed, and return them."""
    fonts, folder, program = sources.tree('dejavu'), SHARED/'fonts', sources.ENGINE/'font_subset.cc'
    # WebKit slants these upright faces for italics.
    names = [f'DejaVu{family}{style}.ttf' for family in ('Sans', 'Serif', 'SansMono') for style in ('', '-Bold')]
    with locked(SHARED/'fonts.lock'):
        points = ''.join(f'{point:x}\n' for first, last in CHARACTERS for point in range(first, last + 1))
        inputs = [sources.SOURCES[name]['sha256'] for name in ('dejavu', 'harfbuzz')]
        signature = hashlib.sha256(''.join([points, digest(program), *inputs]).encode()).hexdigest()
        stamp = folder/'.sos2-fonts'
        if not stamp.is_file() or stamp.read_text() != signature:
            folder.mkdir(parents=True, exist_ok=True)
            harfbuzz, tool = sources.tree('harfbuzz')/'src', folder/'subset'
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O2', '-DNDEBUG', '-DHB_NO_MT',
                            f'-I{harfbuzz}', harfbuzz/'harfbuzz-subset.cc', program, '-o', tool], check=True)
            (folder/'characters').write_text(points)
            for name in names:
                subprocess.run([tool, fonts/'ttf'/name, folder/'characters', folder/name], check=True)
            stamp.write_text(signature)
    return {'/fonts/LICENSE': fonts/'LICENSE', **{f'/fonts/{name}': folder/name for name in names}}
