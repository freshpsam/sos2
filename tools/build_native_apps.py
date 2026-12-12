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


def icon_pixels(path):
    """Decode a square icon.txt into little-endian ARGB8888 pixels."""
    palette, rows = {'.': None}, []
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.startswith('# '):
            continue
        if line.startswith('color '):
            parts = line.split()
            if len(parts) != 3 or len(parts[1]) != 1 or parts[1] in palette or not re.fullmatch(r'[0-9a-fA-F]{6}', parts[2]):
                raise RuntimeError(f'{path}:{number}: expected "color <character> <RRGGBB>"')
            palette[parts[1]] = int(parts[2], 16)
            continue
        rows.append((number, line))
    cells = len(rows)
    if not cells or ICON_SIZE % cells:
        raise RuntimeError(f'{path}: {cells} rows; the side must divide {ICON_SIZE}')
    for number, line in rows:
        if len(line) != cells:
            raise RuntimeError(f'{path}:{number}: rows must be {cells} cells wide')
        unknown = set(line)-set(palette)
        if unknown:
            raise RuntimeError(f'{path}:{number}: undefined colors {"".join(sorted(unknown))}')
    scale = ICON_SIZE//cells
    pixels = bytearray()
    for y in range(ICON_SIZE):
        line = rows[y//scale][1]
        for x in range(ICON_SIZE):
            color = palette[line[x//scale]]
            pixels += struct.pack('<I', 0 if color is None else 0xff000000 | color)
    return bytes(pixels)


def build(directory, work):
    app_id = directory.name
    app_package.validate_id(app_id)
    manifest = json.loads((directory/'app.json').read_text())
    name, libraries = manifest['name'], manifest.get('libraries', [])
    app_package.validate_name(name)
    if not isinstance(libraries, list) or not all(isinstance(lib, str) for lib in libraries):
        raise ValueError(f'{directory}/app.json: "libraries" must be a list of SDK library names')
    icon = icon_pixels(directory/'icon.txt')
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
