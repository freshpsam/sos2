#!/usr/bin/env python3
"""Build Mesa's EGL, OpenGL ES and its Gallium drivers as static archives for
the system's GL library (tools/build_native_gles.py): softpipe, the CPU
renderer, on ARM32 freedreno for the phones' Adreno 3xx, and on x64 iris
(Gen9) for PCs' Intel integrated GPUs, with the libdrm shim (sdk/drm) that
serves their render node over SYS_GPU."""
import argparse
import json
import os
import subprocess
import sys
import arch
from build_native_runtime import ROOT, CPU, link_flags, meson_cross, meson_setup, sdk, sdk_includes
from host_tools import find_tool
from native_sources import apply_patch, digest, download, run_logged, source_tree, write_if_changed

BASE = ROOT/('build/native-mesa'+arch.SUFFIX)
RECORDS = {record['name']: record for record in
           json.loads((ROOT/'tools/browser/native-mesa.lock.json').read_text())['sources']}
MESA = BASE/'src'/('mesa-'+RECORDS['mesa']['version'])
LIBDRM = BASE/'src'/('libdrm-'+RECORDS['libdrm']['version'])
PATCH = ROOT/'tools/browser/patches/mesa-26.2.0-sos2.patch'
BUILD = BASE/'build'
SHIM = BASE/'drm-shim'
OPTIONS = [
    '--buildtype=release', '-Ddefault_library=static', '-Db_staticpic=false',
    '-Dplatforms=', '-Degl-native-platform=surfaceless', '-Degl=enabled', '-Dgles1=disabled', '-Dgles2=enabled',
    '-Dopengl=false', '-Dglx=disabled', '-Dgbm=disabled', '-Dglvnd=disabled', '-Dllvm=disabled',
    '-Dgallium-drivers=softpipe'
    + (',freedreno' if arch.ARCH == 'arm32' else ',iris' if arch.ARCH == 'x64' else ''),
    '-Dfreedreno-kmds=msm', '-Dintel-elk=false',
    '-Dvulkan-drivers=', '-Dvideo-codecs=', '-Dgallium-va=disabled',
    '-Dgallium-rusticl=false', '-Dteflon=false', '-Dmicrosoft-clc=disabled', '-Dmesa-clc=auto',
    '-Dspirv-tools=disabled', '-Dshader-cache=disabled', '-Dzlib=disabled', '-Dzstd=disabled',
    '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dvalgrind=disabled', '-Dlibunwind=disabled',
    '-Dlmsensors=disabled', '-Dandroid-libbacktrace=disabled', '-Dperfetto=false', '-Dbuild-tests=false',
    '-Dtools=', '-Dhtml-docs=disabled',
    # Nothing unwinds through the GL library (sdk/gles/library_cxx.cpp).
    '-Dcpp_eh=none',
]


def compile_flags(cxx=False):
    """Flags for Mesa and the shim. arm-none-eabi defaults to short enums,
    which Mesa's enum bitfields do not fit; the GL and EGL interfaces pass no
    enum types, so programs may mix either size. On x64, Mesa's C++ reads
    its thread_local GL context (statically initialized) without TLS-init
    wrappers: their undefined weak calls would resolve to address 0, out of a
    call's reach from the GL library at 0x1000000000."""
    return [*CPU, *(['-fno-short-enums'] if arch.SHORT_ENUMS else []),
            *(['-fno-extern-tls-init'] if cxx and arch.X64 else []), '-DEGL_NO_PLATFORM_SPECIFIC_TYPES',
            '-ffunction-sections', '-fdata-sections', *sdk_includes(cxx)]


def libraries():
    """The static archives the GL library links, inside one group."""
    return [BUILD/'src/egl/libEGL.a', BUILD/'src/mesa/glapi/es2api/libGLESv2.a',
            BUILD/'src/gallium/targets/dri'/('libgallium-'+RECORDS['mesa']['version']+'.a'), SHIM/'libdrm.a']


def archive(record):
    return ROOT/'build/native-mesa/downloads'/record['url'].rsplit('/', 1)[1]


def fetch():
    for record in RECORDS.values():
        download(record['url'], archive(record), record['sha256'])


def prepare():
    for record, folder in ((RECORDS['mesa'], MESA), (RECORDS['libdrm'], LIBDRM)):
        source_tree(archive(record), folder, record['sha256'])
    apply_patch(MESA, PATCH, '.sos2-patch', 'Mesa')


def run(command, label, env=None):
    run_logged(command, BASE/(label+'.log'), 'Native Mesa', env=env)


def toolchain():
    """The shim's pkg-config file and the meson cross file."""
    version = RECORDS['libdrm']['version']
    write_if_changed(BASE/'pkgconfig/libdrm.pc',
                     'Name: libdrm\nDescription: SOS2 libdrm shim over SYS_GPU (sdk/drm)\nVersion: '+version+'\n'
                     'Cflags: -I'+str(LIBDRM)+' -I'+str(LIBDRM/'include/drm')+'\nLibs: -L'+str(SHIM)+' -ldrm\n')
    # Mesa's 32-bit enums (above) would draw a warning per object mixed with SDK code.
    linking = link_flags(*(['--no-enum-size-warning'] if arch.SHORT_ENUMS else []))
    return meson_cross(BASE, compile_flags(), compile_flags(True), linking, BASE/'pkgconfig')


def shim():
    SHIM.mkdir(parents=True, exist_ok=True)
    run([arch.tool('gcc'), *compile_flags(), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
         # Mesa's own uapi headers first: freedreno's msm structures must match.
         '-I'+str(MESA/'include/drm-uapi'), '-I'+str(LIBDRM), '-I'+str(LIBDRM/'include/drm'),
         '-c', ROOT/'sdk/drm/drm.c', '-o', SHIM/'drm.o'], 'drm-shim')
    (SHIM/'libdrm.a').unlink(missing_ok=True)
    run([arch.tool('ar'), 'rcs', SHIM/'libdrm.a', SHIM/'drm.o'], 'drm-shim-archive')


def environment():
    """The host's Mako, flex and bison, beside Meson (meson_setup)."""
    for variable, executable in (('FLEX', 'flex'), ('BISON', 'bison')):
        if not find_tool(variable, executable):
            raise RuntimeError('Install the host build dependency: '+executable)
    if subprocess.run([sys.executable, '-c', 'import mako'], capture_output=True).returncode:
        raise RuntimeError('Install the host build dependency: python3-mako')
    return os.environ.copy()


def build(jobs):
    sdk()
    prepare()
    cross = toolchain()
    shim()
    env = environment()
    meson_setup(BUILD, MESA, cross, OPTIONS, lambda command: run(command, 'configure', env), digest(PATCH))
    # Only the archives programs link: Mesa's tools and tests (freedreno's
    # among them) are no SOS2 programs.
    run(['ninja', '-C', BUILD, '-j', str(jobs), *(str(library.relative_to(BUILD)) for library in libraries()[:3])],
        'build', env)
    for library in libraries():
        if not library.is_file():
            raise RuntimeError('Mesa build did not produce '+str(library))
    print('Native Mesa:', BUILD, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__ + ' make engine builds it; this fetches its sources.')
    parser.add_argument('command', choices=('fetch',))
    parser.parse_args()
    try:
        fetch()
    except (OSError, RuntimeError) as error:
        parser.exit(1, str(error)+'\n')


if __name__ == '__main__':
    main()
