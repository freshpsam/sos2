"""Make a device's images and release from the engine's bundle, for make redmi2, nexus5, gta7lite,
x64 and x86; or, for make mac, the files that run SOS2 on a Mac."""
import argparse
import importlib
from pathlib import Path
import struct
import subprocess

from engine import bundle
from tools.host import ROOT, digest, write_outputs
from tools.package import mac, release
from tools.targets import TARGETS


def main():
    parser = argparse.ArgumentParser(prog='python3 -m tools.package', description=__doc__)
    parser.add_argument('device', choices=(*TARGETS, 'mac'))
    parser.add_argument('--engine', type=Path, required=True, help='the bundle from make engine')
    parser.add_argument('--release', default=release.default_name(), help='the name in Update (default: %(default)s)')
    args = parser.parse_args()
    if not 1 <= len(args.release) <= 47 or not (args.release.isascii() and args.release.isprintable()):
        parser.error('--release: 1-47 printable ASCII characters')
    try:
        bundle.check(args.engine)
        if args.device == 'mac':
            outputs = mac.package(args.engine)
        else:
            files = bundle.files(args.engine.read_bytes())
            arch = TARGETS[args.device].arch
            if bundle.machine(files[b'/bin/browser']) != bundle.MACHINES[arch]:
                raise RuntimeError(f"{args.engine} is not {arch}'s")
            files |= {b'/system/release': args.release.encode(), b'/system/storage-mode': b'RAM1'}
            outputs = importlib.import_module(f'tools.package.{args.device}').package(files, args.release)
        write_outputs(outputs.items())
    except (OSError, RuntimeError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')
    for path in outputs:
        print(f'{digest(path)}  {path.stat().st_size:>10}  {path.relative_to(ROOT)}')


main()
