#!/usr/bin/env python3
"""QEMU's AArch64 system for a Mac with Apple silicon, which Hypervisor.framework
runs natively. Writes to --output-dir:
  kernel.img         the QEMU kernel, build/resources-arm64/kernel.img
  native-web.bundle  its resources, the engine included (--resources)
  sos2.command       their launcher: tools/run_qemu.py's command line with
                     HVF, a Cocoa window and Core Audio, which finds the other
                     two beside it. Finder opens it in Terminal; QEMU options
                     given to it follow run_qemu.py's, so -smp 2 runs two CPUs.
The Mac needs QEMU 10.2 or later (brew install qemu). Data stays in RAM, as
with make run."""
import argparse
from pathlib import Path
import shlex
import sys

from host_tools import write_outputs
import run_qemu

HEADER = '''#!/bin/sh
# SOS2 on a Mac with Apple silicon, run natively by Hypervisor.framework
# (make mac). Needs QEMU 10.2 or later: brew install qemu. Open it from Finder,
# or run it in Terminal with more QEMU options, such as -smp 2 for two CPUs.
# Data stays in RAM until QEMU closes.
here=$(cd "$(dirname "$0")" && pwd)
PATH=/opt/homebrew/bin:/usr/local/bin:$PATH
if ! command -v qemu-system-aarch64 >/dev/null; then
    echo "QEMU is missing. Install Homebrew (https://brew.sh), then: brew install qemu" >&2
    exit 1
fi
exec '''


def launcher(bundle):
    """The kernel run_qemu.py starts and the script that starts it on a Mac,
    one QEMU option to a line."""
    # virt-10.2 whichever QEMU this host has: from virt-11.1 QEMU leaves the
    # GIC to Hypervisor.framework, whose GICv3 the QEMU kernel has no driver for.
    cmd = run_qemu.command(arch='arm64', bundle=bundle, ram_only=True, accel='hvf', display='cocoa',
                           audio='coreaudio', virt='virt-10.2')
    kernel = Path(cmd[cmd.index('-kernel') + 1])
    beside = {cmd.index('-kernel') + 1: '"$here/kernel.img"', cmd.index('-initrd') + 1: '"$here/native-web.bundle"'}
    lines = ['qemu-system-aarch64']
    for index, word in enumerate(cmd[1:], 1):
        word = beside.get(index) or shlex.quote(word)
        if word.startswith('-'):
            lines.append(word)
        else:
            lines[-1] += ' ' + word
    return kernel, HEADER + ' \\\n    '.join(lines + ['"$@"']) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--resources', type=Path, required=True, help='the engine bundle from make engine')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    kernel, script = launcher(args.resources)
    if not kernel.is_file():
        parser.error(f'{kernel} is missing; run make mac')
    out_dir = args.output_dir.resolve()
    if out_dir in (kernel.resolve().parent, args.resources.resolve().parent):
        parser.error('--output-dir must not overlap the input kernel or bundle directory')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    command = args.output_dir / 'sos2.command'
    write_outputs([(args.output_dir / 'kernel.img', kernel), (args.output_dir / 'native-web.bundle', args.resources),
                   (command, script.encode())])
    command.chmod(0o755)
    print(f'Wrote {args.output_dir}: copy it to the Mac and open sos2.command there.')


if __name__ == '__main__':
    sys.exit(main())
