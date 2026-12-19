"""The target architecture of the native builds: SOS2_ARCH=arm32 (QEMU's ARM
machine, the Redmi 2 and the Nexus 5), arm64 (QEMU's AArch64 machine and the
Galaxy Tab A7 Lite), x64 (QEMU's microvm and PCs) or x86 (the v86 emulator's
32-bit PC). The default is the host's own (host_tools.host_arch).

Each builds into directories ending in its name, such as
build/native-webkit-arm32; the unsuffixed ones hold what all share, the
downloads and fonts. The cross tools are the distro's: ARM32's
arm-none-eabi toolchain, and for the others its GCC and binutils through
tools/system_tools.py's shims, or whatever <ARCH>_PREFIX names.
"""
import configparser
import os
from pathlib import Path
from host_tools import host_arch

ROOT = Path(__file__).resolve().parents[1]
ARCH = os.environ.get('SOS2_ARCH') or host_arch()
SETTINGS = ROOT/'sdk/architectures.ini'
architectures = configparser.ConfigParser(interpolation=None)
with SETTINGS.open() as source:
    architectures.read_file(source)
if ARCH not in architectures:
    raise SystemExit(f'SOS2_ARCH must be arm32, arm64, x64 or x86, not {ARCH!r}')
ARM64 = ARCH == 'arm64'
X64 = ARCH == 'x64'
X86 = ARCH == 'x86'
target = architectures[ARCH]
TRIPLE = target['triple']
SUFFIX = '-'+ARCH
# ARM32 uses Thumb-2 to fit the phone boot partitions. x64 needs RIP-relative
# loads at its high link address and --no-relax to keep them RIP-relative.
CPU = target['cpu_flags'].split()
LINK = target['link_options'].split()
LIBGCC = target['gcc_libs'].split()
MESON_CPU = tuple(target['meson_cpu'].split())
CMAKE_TOOLCHAIN = ROOT/'sdk'/f'sos2-{ARCH}.cmake'
CMAKE_INPUTS = (CMAKE_TOOLCHAIN, ROOT/'sdk/sos2-toolchain.cmake', SETTINGS)
LINKER_SCRIPT = ROOT/'sdk/runtime'/f'linker-{ARCH}.ld'
# ARM EABI defaults to short enums; the other ABIs have none.
SHORT_ENUMS = ARCH == 'arm32'
# ARM32 runs on the phones, whose boot partitions (the Nexus 5's 22 MiB) hold
# the whole system: its builds leave out what pages need least, such as AVIF
# images, VP8 and VP9 video and the HRTF panner's data.
COMPACT = ARCH == 'arm32'


def _shims():
    """Whether the build's tools are tools/system_tools.py's shims: no
    <ARCH>_PREFIX, or one naming them (make's default)."""
    configured = os.environ.get(ARCH.upper()+'_PREFIX')
    shims = (ROOT/'build/system-tools').resolve()
    return not configured or (bool(os.path.dirname(configured)) and
                              Path(ROOT, configured).resolve().is_relative_to(shims))


# The shims go first on PATH, so that configure scripts which look the target
# tools up by name (Newlib's, libstdc++'s) find them too. A toolchain
# <ARCH>_PREFIX names instead is used alone.
if ARCH != 'arm32' and _shims():
    import system_tools
    os.environ['PATH'] = os.pathsep.join([str(system_tools.generate(TRIPLE)), os.environ.get('PATH', '')])


def prefix():
    """Use <ARCH>_PREFIX or the triple. Resolve paths from the project root
    before configure and build steps change working directory."""
    configured = os.environ.get(ARCH.upper()+'_PREFIX') or TRIPLE+'-'
    return os.path.join(ROOT, configured) if os.path.dirname(configured) else configured


def tool(name):
    """A cross tool by its short name, such as gcc, g++, ar, ranlib or strip."""
    return prefix()+name
