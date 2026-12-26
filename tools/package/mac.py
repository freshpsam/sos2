"""QEMU's AArch64 system for a Mac with Apple silicon, which Hypervisor.framework runs natively:
the kernel, the engine's bundle and sos2.command, their launcher."""
from pathlib import Path
import shlex

from tools import qemu
from tools.host import ROOT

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


def package(bundle):
    # virt-10.2 whichever QEMU this computer has: from virt-11.1 on, QEMU leaves
    # the GIC to Hypervisor.framework, whose GICv3 this kernel cannot drive.
    command = qemu.command('arm64', bundle, accel='hvf', display='cocoa', audio='coreaudio', machine='virt-10.2')
    words = iter(command[1:])
    files = {'-kernel': 'kernel.img', '-initrd': 'system.bundle'}
    lines = ['qemu-system-aarch64']
    contents = {}
    for word in words:
        if word in files:
            contents[files[word]] = Path(next(words)).read_bytes()
            lines.append(f'{word} "$here/{files[word]}"')
        elif word.startswith('-'):
            lines.append(word)
        else:
            lines[-1] += f' {shlex.quote(word)}'
    contents['sos2.command'] = (HEADER + ' \\\n    '.join([*lines, '"$@"']) + '\n').encode()
    return {ROOT/f'build/mac/{name}': data for name, data in contents.items()}
