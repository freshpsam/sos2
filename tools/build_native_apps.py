"""Build installable apps with the target SDK. A full build replaces its catalog."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import arch
import app_package
import build_native_runtime as runtime
from host_tools import write_outputs

ROOT = runtime.ROOT
ICON_SIZE = app_package.ICON_SIZE


def icon_pixels(icon, path):
    """Expand the manifest's square pixel art into little-endian ARGB8888."""
    if (not isinstance(icon, dict) or not isinstance(icon.get('colors'), dict) or
            not isinstance(icon.get('rows'), list)):
        raise ValueError(f'{path}: "icon" needs a "colors" object and a "rows" array')
    palette = {'.': bytes(4)}
    for symbol, rgb in icon['colors'].items():
        if len(symbol) != 1 or symbol == '.':
            raise ValueError(f'{path}: icon color keys must be single characters other than "."')
        if not isinstance(rgb, str) or not re.fullmatch(r'[0-9a-fA-F]{6}', rgb):
            raise ValueError(f'{path}: expected RRGGBB for icon color {symbol!r}')
        palette[symbol] = struct.pack('<I', 0xff000000 | int(rgb, 16))
    rows = icon['rows']
    cells = len(rows)
    if not cells or ICON_SIZE % cells:
        raise ValueError(f'{path}: the icon must have a positive number of rows that divides {ICON_SIZE}')
    scale = ICON_SIZE // cells
    pixels = bytearray()
    for number, row in enumerate(rows, 1):
        if not isinstance(row, str) or len(row) != cells:
            raise ValueError(f'{path}: icon row {number} must be a string {cells} cells wide')
        unknown = set(row) - palette.keys()
        if unknown:
            raise ValueError(f'{path}: icon row {number} has undefined colors {"".join(sorted(unknown))!r}')
        pixels += b''.join(palette[cell] * scale for cell in row) * scale
    return bytes(pixels)


def build(directory, work):
    app_id = directory.name
    app_package.validate_id(app_id)
    path = directory/'app.json'

    # A repeated color must not silently repaint the earlier one.
    def unique_fields(pairs):
        fields = {}
        for key, value in pairs:
            if key in fields:
                raise ValueError(f'{path}: duplicate key {key!r}')
            fields[key] = value
        return fields

    manifest = json.loads(path.read_text(), object_pairs_hook=unique_fields)
    if not isinstance(manifest, dict):
        raise ValueError(f'{path}: expected an app object')
    name, libraries = manifest.get('name'), manifest.get('libraries', [])
    app_package.validate_name(name)
    if not isinstance(libraries, list) or not all(isinstance(lib, str) for lib in libraries):
        raise ValueError(f'{path}: "libraries" must be a list of SDK library names')
    icon = icon_pixels(manifest.get('icon'), path)
    program = runtime.build_program(directory, work/app_id, libraries)
    package = work/f'{app_id}.sos2app'
    return package, app_package.write_package(package, app_id, name, icon, program, arch.ARCH)


def build_catalog(sources, output, selected=None):
    if selected:
        app_package.validate_id(selected)
        directories = [sources/selected]
    else:
        directories = sorted(path for path in sources.iterdir() if path.is_dir() and not path.name.startswith('.'))
    if not (runtime.SYSROOT/'lib/libgraphics.a').is_file():
        raise RuntimeError(f'prepare the C SDK with make sdk ARCH={arch.ARCH}')
    output.mkdir(parents=True, exist_ok=True)
    index = output/'index.txt'
    # Hold the lock through publication so simultaneous single-app builds merge their entries.
    with (output/'.build.lock').open('a') as lock, tempfile.TemporaryDirectory(dir=output) as staging:
        fcntl.flock(lock, fcntl.LOCK_EX)
        entries = app_package.parse_index(index.read_bytes()) if selected and index.exists() else {}
        outputs = []
        for directory in directories:
            package, entry = build(directory, Path(staging))
            outputs.append((output/package.name, package))
            entries[entry.id] = entry
        write_outputs([*outputs, (index, app_package.index_bytes(entries))])
        if not selected:
            for stale in output.glob('*.sos2app'):
                if stale.stem not in entries:
                    stale.unlink()
    print(f'{index}: {len(entries)} apps for {arch.ARCH}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', default=os.environ.get('APP') or None,
                        help='build just this id and keep the other catalog entries')
    parser.add_argument('--source-dir', type=Path, default=ROOT/'apps')
    parser.add_argument('--output-dir', type=Path, default=ROOT/'build'/('apps-'+arch.ARCH))
    args = parser.parse_args()
    try:
        build_catalog(args.source_dir.resolve(), args.output_dir.resolve(), args.app)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
