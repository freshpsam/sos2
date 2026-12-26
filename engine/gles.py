"""The system's GL library, /lib/gles, and the SDK's libgles, which programs link to use it
(sdk/gles).

The library is a static image at USER_LIBRARY_BASE (sdk/include/user_abi.h): Mesa, a header
(sdk/runtime/library.h), and private copies of what keeps no state (Newlib's string and
number functions, libm, libgcc). Everything that keeps state is the program's, reached
through a table (sdk/gles/imports.list). The link refuses an undefined symbol the list lacks."""
import re
import subprocess

from engine import mesa, sdk, sources
from engine.arch import CPU, LIB, LINK, SYSROOT, tool
from engine.steps import compile_files, run, static_library
from tools.host import copy_if_changed, write_if_changed

GLES = sdk.SDK/'gles'
# What the library must never link privately: Newlib's stdio, allocator,
# reentrancy and system-call state, which are the program's.
STATEFUL = {'__sinit', '__sfp', '_impure_ptr', '_impure_data', '__malloc_av_', '_sbrk', '_sbrk_r', '_open_r',
            '_write_r', '_read_r', '_close_r', '__sglue', '_fflush_r', '__retarget_lock_acquire_recursive', '_mallocr',
            '_global_impure_ptr'}


def functions():
    """Every EGL 1.5 and OpenGL ES 3.2 function, from Mesa's headers."""
    headers = sources.tree('mesa')/'include'
    names = (re.findall(r'EGLAPIENTRY\s+(egl\w+)\s*\(', (headers/'EGL/egl.h').read_text()) +
             re.findall(r'GL_APIENTRY\s+(gl\w+)\s*\(', (headers/'GLES3/gl32.h').read_text()))
    return list(dict.fromkeys(names))


def build():
    """Build the library, returning it, and libgles with EGL's and OpenGL ES's headers."""
    build, headers = sources.build('gles'), sources.tree('mesa')/'include'
    for name, names in (('imports', sdk.names(GLES/'imports.list')), ('functions', functions())):
        write_if_changed(build/f'{name}.inc', ''.join(f'X({name})\n' for name in names))
    flags = [*sdk.OWN, f'-I{build}']
    static_library(LIB/'libgles.a', compile_files(
        [GLES/'gles.c', GLES/'stubs.S'], build/'program', *sdk.flags(), *flags, '-DEGL_NO_PLATFORM_SPECIFIC_TYPES',
        f'-I{headers}'))
    for folder in ('EGL', 'GLES2', 'GLES3', 'KHR'):
        for header in (headers/folder).glob('*.h'):
            copy_if_changed(header, SYSROOT/'include'/folder/header.name)

    objects = [*compile_files([GLES/'library.c', GLES/'stubs.S'], build/'library', *sdk.flags(), *flags,
                              '-DSOS2_LIBRARY'),
               *compile_files([GLES/'library_cxx.cpp'], build/'library', *sdk.flags(True), *flags, '-fno-exceptions',
                              '-fno-rtti', compiler='g++')]
    script, linked, library = build/'library.ld', build/'gles.elf', build/'gles'
    sdk.linker_script(GLES/'library.ld', script)
    run([tool('gcc'), *CPU, '-static', '-nostdlib', '-T', script,
         '-Wl,' + ','.join(['-z', 'max-page-size=4096', '-z', 'noexecstack', '--gc-sections', f'-Map={linked}.map',
                            *mesa.LINK_OPTIONS, *LINK]),
         '-o', linked, *objects, '-Wl,--start-group', *mesa.build(), '-Wl,--end-group', f'-L{LIB}',
         '-Wl,--start-group', '-lc', '-lm', '-lsupc++', '-lstdc++', '-lgcc', '-Wl,--end-group'], 'gles-link')
    defined = subprocess.check_output([tool('nm'), '--defined-only', '--format=just-symbols', linked], text=True)
    if private := STATEFUL & set(defined.split()):
        raise RuntimeError(f"The GL library has state of its own: {', '.join(sorted(private))}; add what calls it to "
                           'sdk/gles/imports.list')
    subprocess.run([tool('strip'), '--strip-unneeded', '-o', library, linked], check=True)
    return library
