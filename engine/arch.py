"""The architecture the engine is built for: SOS2_ARCH=arm32 (QEMU's ARM machine, the
Redmi 2 and the Nexus 5), arm64 (QEMU's AArch64 machine and the Galaxy Tab A7 Lite),
x64 (QEMU's microvm and PCs) or x86 (the v86 emulator's 32-bit PC), by default the
host's own. JOBS is the number of compilers at a time.

The cross tools are the distro's: ARM32's arm-none-eabi toolchain, and for the others
its GCC and binutils through tools/toolchain.py's shims. <ARCH>_PREFIX names others.
"""
import os

from tools import toolchain
from tools.host import ROOT, host_arch

# GCC's target, compiler flags and linker options.
TARGETS = {
    # Thumb-2, to fit the phones' boot partitions.
    'arm32': ('arm-none-eabi', '-mthumb -mcpu=cortex-a15 -mtune=cortex-a53 -mfpu=neon-vfpv4 -mfloat-abi=hard', ''),
    'arm64': ('aarch64-none-elf', '-mcpu=cortex-a53 -mfix-cortex-a53-835769 -mfix-cortex-a53-843419',
              '--fix-cortex-a53-843419'),
    # Loads relative to the instruction, which reach a program's high address, and
    # --no-relax, which keeps them.
    'x64': ('x86_64-elf', '-march=x86-64-v2 -mtune=generic -fpie', '--no-relax'),
    'x86': ('i686-elf', '-march=i686 -msse2 -mfpmath=sse -mtune=generic', ''),
}
ARCH = os.environ.get('SOS2_ARCH') or host_arch()
if ARCH not in TARGETS:
    raise SystemExit(f'SOS2_ARCH must be arm32, arm64, x64 or x86, not {ARCH!r}')
TRIPLE, CPU, LINK = TARGETS[ARCH][0], TARGETS[ARCH][1].split(), TARGETS[ARCH][2].split()
PROCESSOR = TRIPLE.split('-')[0]
JOBS = int(os.environ.get('JOBS') or 8)
# ARM32 runs on the phones, whose boot partitions (the Nexus 5's 22 MiB) hold
# the whole system: its builds leave out what pages need least, such as AVIF
# images, VP8 and VP9 video and the HRTF panner's data.
COMPACT = ARCH == 'arm32'

OUT = ROOT/'build/engine'/ARCH
SHARED = ROOT/'build/engine/shared'  # what every architecture uses
SYSROOT = OUT/'sysroot'/TRIPLE
LIB = SYSROOT/'lib'

PREFIX = os.environ.get(f'{ARCH.upper()}_PREFIX') or (
    TRIPLE + '-' if ARCH == 'arm32' else f'{toolchain.generate(TRIPLE)}/{TRIPLE}-')
if os.path.dirname(PREFIX):
    # Build steps run in other folders, and configure scripts (Newlib's,
    # libstdc++'s) look some of the tools up by name.
    PREFIX = str(ROOT/PREFIX)
    os.environ['PATH'] = os.pathsep.join([os.path.dirname(PREFIX), os.environ.get('PATH', '')])


def tool(name):
    """A cross tool by its short name, such as gcc, g++, ar, ranlib or strip."""
    return PREFIX + name
