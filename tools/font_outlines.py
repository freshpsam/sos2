"""Write kernel/font_outlines.h: DejaVu Sans Mono's outlines of the printable
ASCII characters, which kernel/graphics.c renders at any size for the desktop
and the apps (the same faces the browser bundles, tools/browser_fonts.py).

    python3 tools/font_outlines.py \
        build/native-webkit-x64/dependencies/src/fonts/ttf/DejaVuSansMono.ttf

Each contour starts on the outline and alternates as TrueType's do, with the
on-curve points TrueType leaves implied between two control points written
out: a point is on the outline, or the control point of a quadratic curve
from the point before it to the point after it."""
import hashlib
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'kernel/font_outlines.h'
FIRST, LAST = 0x20, 0x7e

LICENSE = '''\
 * Bitstream Vera Fonts Copyright (c) 2003 by Bitstream, Inc. All Rights
 * Reserved. Bitstream Vera is a trademark of Bitstream, Inc. DejaVu changes
 * are in public domain.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of the fonts accompanying this license ("Fonts") and associated
 * documentation files (the "Font Software"), to reproduce and distribute the
 * Font Software, including without limitation the rights to use, copy, merge,
 * publish, distribute, and/or sell copies of the Font Software, and to permit
 * persons to whom the Font Software is furnished to do so, subject to the
 * following conditions:
 *
 * The above copyright and trademark notices and this permission notice shall
 * be included in all copies of one or more of the Font Software typefaces.
 *
 * The Font Software may be modified, altered, or added to, and in particular
 * the designs of glyphs or characters in the Fonts may be modified and
 * additional glyphs or characters may be added to the Fonts, only if the fonts
 * are renamed to names not containing either the words "Bitstream" or the word
 * "Vera".
 *
 * This License becomes null and void to the extent applicable to Fonts or
 * Font Software that has been modified and is distributed under the
 * "Bitstream Vera" names.
 *
 * The Font Software may be sold as part of a larger software package but no
 * copy of one or more of the Font Software typefaces may be sold by itself.
 *
 * THE FONT SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF COPYRIGHT, PATENT,
 * TRADEMARK, OR OTHER RIGHT. IN NO EVENT SHALL BITSTREAM OR THE GNOME
 * FOUNDATION BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, INCLUDING
 * ANY GENERAL, SPECIAL, INDIRECT, INCIDENTAL, OR CONSEQUENTIAL DAMAGES,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * THE USE OR INABILITY TO USE THE FONT SOFTWARE OR FROM OTHER DEALINGS IN THE
 * FONT SOFTWARE.
 *
 * Except as contained in this notice, the names of Gnome, the Gnome
 * Foundation, and Bitstream Inc., shall not be used in advertising or
 * otherwise to promote the sale, use or other dealings in this Font Software
 * without prior written authorization from the Gnome Foundation or Bitstream
 * Inc., respectively.'''


def tables(data):
    count = struct.unpack_from('>H', data, 4)[0]
    found = {}
    for i in range(count):
        tag, _, offset, length = struct.unpack_from('>4sIII', data, 12 + 16 * i)
        found[tag.decode('ascii')] = data[offset:offset + length]
    return found


def character_map(cmap):
    """Format 4 of the Windows Unicode subtable: code point to glyph."""
    for i in range(struct.unpack_from('>H', cmap, 2)[0]):
        platform, encoding, offset = struct.unpack_from('>HHI', cmap, 4 + 8 * i)
        if (platform, encoding) == (3, 1) and struct.unpack_from('>H', cmap, offset)[0] == 4:
            break
    else:
        raise SystemExit('no format 4 Unicode character map')
    segments = struct.unpack_from('>H', cmap, offset + 6)[0] // 2
    ends = offset + 14
    starts = ends + 2 * segments + 2
    deltas = starts + 2 * segments
    ranges = deltas + 2 * segments
    glyphs = {}
    for s in range(segments):
        end = struct.unpack_from('>H', cmap, ends + 2 * s)[0]
        start = struct.unpack_from('>H', cmap, starts + 2 * s)[0]
        delta = struct.unpack_from('>h', cmap, deltas + 2 * s)[0]
        range_offset = struct.unpack_from('>H', cmap, ranges + 2 * s)[0]
        for code in range(max(start, FIRST), min(end, LAST) + 1):
            if range_offset:
                at = ranges + 2 * s + range_offset + 2 * (code - start)
                glyph = struct.unpack_from('>H', cmap, at)[0]
                glyph = (glyph + delta) & 0xffff if glyph else 0
            else:
                glyph = (code + delta) & 0xffff
            glyphs[code] = glyph
    return glyphs


def outline(glyf, loca, index):
    """The glyph's contours as lists of (x, y, on the outline)."""
    start, end = loca[index], loca[index + 1]
    if start == end:
        return []
    data = glyf[start:end]
    contours = struct.unpack_from('>h', data, 0)[0]
    if contours < 0:
        result, at = [], 10
        while True:
            flags, component = struct.unpack_from('>HH', data, at)
            at += 4
            if flags & 1:
                dx, dy = struct.unpack_from('>hh', data, at)
                at += 4
            else:
                dx, dy = struct.unpack_from('>bb', data, at)
                at += 2
            if not flags & 2 or flags & (8 | 0x40 | 0x80):
                raise SystemExit(f'glyph {index}: unsupported component transform')
            result += [[(x + dx, y + dy, on) for x, y, on in c]
                       for c in outline(glyf, loca, component)]
            if not flags & 0x20:
                return result
    ends = struct.unpack_from(f'>{contours}H', data, 10)
    at = 10 + 2 * contours
    at += 2 + struct.unpack_from('>H', data, at)[0]
    count = ends[-1] + 1
    flags = []
    while len(flags) < count:
        flag = data[at]
        at += 1
        repeat = 1
        if flag & 8:
            repeat += data[at]
            at += 1
        flags += [flag] * repeat
    coordinates = []
    for short, same in ((2, 16), (4, 32)):
        value, values = 0, []
        for flag in flags:
            if flag & short:
                step = data[at]
                at += 1
                value += step if flag & same else -step
            elif not flag & same:
                value += struct.unpack_from('>h', data, at)[0]
                at += 2
            values.append(value)
        coordinates.append(values)
    points = [(x, y, bool(f & 1)) for x, y, f in zip(coordinates[0], coordinates[1], flags)]
    result, first = [], 0
    for last in ends:
        result.append(points[first:last + 1])
        first = last + 1
    return result


def explicit(contour):
    """The contour from a point on it, with the implied points written out."""
    full = []
    for i, (x, y, on) in enumerate(contour):
        px, py, pon = contour[i - 1]
        if not on and not pon:
            full.append(((x + px + 1) // 2, (y + py + 1) // 2, True))
        full.append((x, y, on))
    start = next(i for i, p in enumerate(full) if p[2])
    return full[start:] + full[:start]


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    path = Path(sys.argv[1])
    data = path.read_bytes()
    t = tables(data)
    units = struct.unpack_from('>H', t['head'], 18)[0]
    long_offsets = struct.unpack_from('>h', t['head'], 50)[0]
    glyph_count = struct.unpack_from('>H', t['maxp'], 4)[0]
    if long_offsets:
        loca = struct.unpack_from(f'>{glyph_count + 1}I', t['loca'])
    else:
        loca = [2 * o for o in struct.unpack_from(f'>{glyph_count + 1}H', t['loca'])]
    advance = struct.unpack_from('>H', t['hmtx'], 0)[0]
    ascender, descender = struct.unpack_from('>hh', t['hhea'], 4)
    glyphs = character_map(t['cmap'])
    entries, points = [], []
    for code in range(FIRST, LAST + 1):
        index = glyphs.get(code, 0)
        metrics = struct.unpack_from('>H', t['hhea'], 34)[0]
        if struct.unpack_from('>H', t['hmtx'], 4 * min(index, metrics - 1))[0] != advance:
            raise SystemExit(f'{chr(code)!r}: not the font\'s one advance')
        contours = [explicit(c) for c in outline(t['glyf'], loca, index)]
        every = [p for c in contours for p in c]
        box = (min(p[0] for p in every), min(p[1] for p in every),
               max(p[0] for p in every), max(p[1] for p in every)) if every else (0, 0, 0, 0)
        # kernel/graphics.c sizes its glyph bitmaps by the line.
        if box[1] < descender or box[3] > ascender or box[2] - box[0] > ascender - descender:
            raise SystemExit(f'{chr(code)!r}: outside the line')
        entries.append((code, len(points), len(contours), box))
        for c in contours:
            points.append(len(c))
            for x, y, on in c:
                points += [2 * x + (0 if on else 1), y]
    if len(points) > 65535:
        raise SystemExit('too many points for 16-bit offsets')
    lines = [
        f'/* Generated by tools/font_outlines.py from DejaVu Sans Mono 2.37\'s {path.name},',
        f' * SHA-256 {hashlib.sha256(data).hexdigest()}:',
        ' * the outlines of the printable ASCII characters, which kernel/graphics.c',
        ' * renders. Each glyph\'s contours follow one another in font_points from its first: a',
        ' * contour\'s point count, then each point as 2x+c, y in font units (y up),',
        ' * c 1 for the control point of a quadratic curve between the points beside',
        ' * it, 0 for a point on the outline. A contour starts on the outline and',
        ' * closes back to its start.',
        ' *',
        LICENSE,
        ' */',
        '/* The font\'s units to the em, every glyph\'s advance, the characters\' codes,',
        ' * and its line, as its designer spaces lines: from its ascender above the',
        ' * baseline to its descender below it (hhea), which holds every glyph, none',
        ' * of them wider than the line is tall. */',
        f'enum {{ FONT_UNITS = {units}, FONT_ADVANCE = {advance}, FONT_FIRST = {FIRST},',
        f'       FONT_LAST = {LAST}, FONT_ASCENT = {ascender},',
        f'       FONT_DESCENT = {-descender} }};',
        '',
        'static const struct font_glyph {',
        '    uint16_t first, contours;',
        '    int16_t x0, y0, x1, y1; /* the outline\'s bounds */',
        '} font_glyphs[FONT_LAST - FONT_FIRST + 1] = {',
    ]
    for code, first, count, box in entries:
        bounds = ', '.join(str(v) for v in box)
        lines.append(f'    {{{first}, {count}, {bounds}}}, /* {chr(code)!r} */'
                     .replace("'\\\\'", 'backslash').replace("'*'", 'star').replace("'/'", 'slash'))
    lines += ['};', '', 'static const int16_t font_points[] = {']
    row = []
    for value in points:
        row.append(str(value))
        if len(', '.join(row)) > 88:
            lines.append('    ' + ', '.join(row[:-1]) + ',')
            row = row[-1:]
    lines.append('    ' + ', '.join(row) + '};')
    OUTPUT.write_text('\n'.join(lines) + '\n')
    print(f'{OUTPUT.relative_to(ROOT)}: {len(entries)} glyphs, {len(points)} values')


if __name__ == '__main__':
    main()
