"""Mesa's EGL, OpenGL ES and Gallium drivers, as static archives for the system's GL library
(gles.py): softpipe, which draws on the CPU; on ARM32 freedreno, for the phones' Adreno
3xx; and on x64 iris (Gen9), for PCs' Intel graphics. Their render node is the kernel's
SYS_GPU, through SOS2's libdrm (sdk/drm)."""
import subprocess
import sys

from engine import sdk, sources
from engine.arch import ARCH, JOBS, OUT
from engine.steps import compile_files, run, static_library
from tools.host import find_tool, write_if_changed

DRIVERS = {'arm32': 'softpipe,freedreno', 'x64': 'softpipe,iris'}.get(ARCH, 'softpipe')
OPTIONS = [
    '--buildtype=release', '-Ddefault_library=static', '-Db_staticpic=false',
    '-Dplatforms=', '-Degl-native-platform=surfaceless', '-Degl=enabled', '-Dgles1=disabled', '-Dgles2=enabled',
    '-Dopengl=false', '-Dglx=disabled', '-Dgbm=disabled', '-Dglvnd=disabled', '-Dllvm=disabled',
    f'-Dgallium-drivers={DRIVERS}', '-Dfreedreno-kmds=msm', '-Dintel-elk=false',
    '-Dvulkan-drivers=', '-Dvideo-codecs=', '-Dgallium-va=disabled',
    '-Dgallium-rusticl=false', '-Dteflon=false', '-Dmicrosoft-clc=disabled', '-Dmesa-clc=auto',
    '-Dspirv-tools=disabled', '-Dshader-cache=disabled', '-Dzlib=disabled', '-Dzstd=disabled',
    '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dvalgrind=disabled', '-Dlibunwind=disabled',
    '-Dlmsensors=disabled', '-Dandroid-libbacktrace=disabled', '-Dperfetto=false', '-Dbuild-tests=false',
    '-Dtools=', '-Dhtml-docs=disabled',
    # Nothing unwinds through the GL library (sdk/gles/library_cxx.cpp).
    '-Dcpp_eh=none']
LIBDRM = OUT/'libdrm'


def compile_flags(cxx=False):
    """Flags for Mesa and libdrm. ARM32's GCC defaults to short enums, which Mesa's enum bit-fields do
    not fit; the GL and EGL interfaces pass no enum types, so programs may mix either size. On x64,
    Mesa's C++ reads its thread_local GL context (statically initialized) without TLS-init wrappers:
    their undefined weak calls would resolve to address 0, out of a call's reach from the GL library
    at 0x1000000000."""
    return [*sdk.CODE, *(['-fno-short-enums'] if ARCH == 'arm32' else []),
            *(['-fno-extern-tls-init'] if cxx and ARCH == 'x64' else []), '-DEGL_NO_PLATFORM_SPECIFIC_TYPES',
            *sdk.includes(cxx)]


# Mesa's enums (above) would draw a warning for each object mixed with the SDK's.
LINK_OPTIONS = ['--no-enum-size-warning'] if ARCH == 'arm32' else []


def libdrm(mesa):
    """SOS2's libdrm, with upstream's headers, and what pkg-config tells Mesa of it."""
    headers = sources.tree('libdrm')
    static_library(LIBDRM/'libdrm.a', compile_files(
        [sdk.SDK/'drm/drm.c'], sources.build('libdrm'), *compile_flags(), '-std=c11', '-O2', *sdk.OWN,
        # Mesa's own kernel headers first: freedreno's msm structures must match.
        f'-I{mesa}/include/drm-uapi', f'-I{headers}', f'-I{headers}/include/drm'))
    write_if_changed(LIBDRM/'libdrm.pc',
                     f"Name: libdrm\nDescription: SOS2's libdrm\nVersion: {sources.SOURCES['libdrm']['version']}\n"
                     f'Cflags: -I{headers} -I{headers}/include/drm\nLibs: -L{LIBDRM} -ldrm\n')


def build():
    """Build Mesa; returns the archives that programs link, in one group."""
    for name in ('flex', 'bison'):
        if not find_tool(name):
            raise RuntimeError(f'Install the host build dependency: {name}')
    if subprocess.run([sys.executable, '-c', 'import mako'], capture_output=True).returncode:
        raise RuntimeError('Install the host build dependency: python3-mako')
    mesa, build = sources.tree('mesa'), sources.build('mesa')
    libdrm(mesa)
    sdk.meson(build, mesa, OPTIONS, (mesa/'.sos2-patch').read_text(), c_flags=compile_flags(),
              cxx_flags=compile_flags(True), linking=sdk.link_flags(*LINK_OPTIONS), pkg_config=LIBDRM)
    # Not Mesa's tools and tests, which are no SOS2 programs.
    archives = ['src/egl/libEGL.a', 'src/mesa/glapi/es2api/libGLESv2.a',
                f"src/gallium/targets/dri/libgallium-{sources.SOURCES['mesa']['version']}.a"]
    run(['ninja', '-C', build, '-j', JOBS, *archives], 'mesa')
    return [*(build/archive for archive in archives), LIBDRM/'libdrm.a']
