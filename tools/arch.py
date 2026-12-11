"""The target architecture of the native builds: SOS2_ARCH=arm32 (the default:
QEMU's ARM machine, the Redmi 2 and the Nexus 5), arm64 (QEMU's AArch64
machine and the Galaxy Tab A7 Lite), x64 (QEMU's microvm and PCs) or x86
(the v86 emulator's 32-bit PC).

Each builds into directories ending in its name, such as
build/native-webkit-arm32; the unsuffixed ones hold what all share, the
downloads and fonts. The cross tools are the distro's: ARM32's
arm-none-eabi toolchain, and for the others its GCC and binutils through
tools/system_tools.py's shims, or whatever <ARCH>_PREFIX names.
"""
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARCH = os.environ.get('SOS2_ARCH', 'arm32')
if ARCH not in ('arm32', 'arm64', 'x64', 'x86'):
    raise SystemExit(f'SOS2_ARCH must be arm32, arm64, x64 or x86, not {ARCH!r}')
ARM64 = ARCH == 'arm64'
X64 = ARCH == 'x64'
X86 = ARCH == 'x86'
TRIPLE = {'arm32': 'arm-none-eabi', 'arm64': 'aarch64-none-elf', 'x64': 'x86_64-elf', 'x86': 'i686-elf'}[ARCH]
SUFFIX = '-'+ARCH
# ARMv7 code that QEMU's Cortex-A15 runs, scheduled for the phone's in-order
# Cortex-A53, as Thumb-2 like WebKit's own: in ARM code the engine's
# libraries took 4 MB more memory (compressed, about the same) for no speed;
# threads may start in either (arch/arm32/include/arch/context.h). sdk/sos2-arm32.cmake repeats this for
# CMake builds. arm64 stays
# at ARMv8.0 (JavaScriptCore takes its CPU features from these flags) with the
# Cortex-A53 errata fixes; sdk/sos2-arm64.cmake repeats them. x64 is
# x86-64-v2 (SSE4.2, POPCNT) and RIP-relative (-fpie): programs are linked at
# 0x1010000000, beyond the small code model's absolute addresses, and the
# kernel saves no AVX state; sdk/sos2-x64.cmake repeats them. x86 is i686 with
# SSE2 for its floating point (the kernel saves SSE state with FXSAVE), at
# fixed addresses; sdk/sos2-x86.cmake repeats them.
CPU = {'arm32': ['-mthumb', '-mcpu=cortex-a15', '-mtune=cortex-a53', '-mfpu=neon-vfpv4', '-mfloat-abi=hard'],
       'arm64': ['-mcpu=cortex-a53', '-mfix-cortex-a53-835769', '-mfix-cortex-a53-843419'],
       'x64': ['-march=x86-64-v2', '-mtune=generic', '-fpie'],
       'x86': ['-march=i686', '-msse2', '-mfpmath=sse', '-mtune=generic']}[ARCH]
# x64's --no-relax: ld would otherwise turn a GOT load (mov foo@GOTPCREL)
# into a 32-bit absolute immediate, which addresses at 0x1010000000 overflow;
# with it, ld makes them RIP-relative (lea foo(%rip)).
LINK = {'arm32': [], 'arm64': ['--fix-cortex-a53-843419', '--wrap=_Unwind_Find_FDE'],
        'x64': ['--wrap=_Unwind_Find_FDE', '--no-relax'], 'x86': ['--wrap=_Unwind_Find_FDE']}[ARCH]
CMAKE_TOOLCHAIN = ROOT/'sdk'/f'sos2-{ARCH}.cmake'
LINKER_SCRIPT = ROOT/'sdk/runtime'/f'linker-{ARCH}.ld'
# Meson's host_machine for the cross builds.
MESON_CPU = {'arm32': ('arm', 'cortex-a15'), 'arm64': ('aarch64', 'cortex-a53'), 'x64': ('x86_64', 'x86_64'),
             'x86': ('x86', 'i686')}[ARCH]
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
