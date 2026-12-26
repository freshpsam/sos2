"""Shell (programs/shell), with what it builds apps from on the device: TinyCC, the app
runtimes and the C headers."""
import json
from pathlib import Path
import re
import subprocess

from engine import gles, sdk, sources
from engine.arch import CPU, SYSROOT, tool
from engine.steps import compile_files, run
from tools.host import ROOT, write_if_changed

SHELL, HTTP, RABBIT2, APP = ROOT/'programs/shell', ROOT/'programs/http', sdk.SDK/'rabbit2', sdk.SDK/'app'
# What apps may include, with all that these headers include.
HEADERS = ('sos2.h sos2/graphics.h sos2/gles.h sos2/terminal.h arpa/inet.h assert.h ctype.h dirent.h errno.h fcntl.h '
           'inttypes.h limits.h math.h pthread.h stdint.h stdio.h stdlib.h string.h sys/mman.h sys/stat.h '
           'sys/statvfs.h time.h unistd.h').split()


def headers(tinycc):
    """The SDK's headers, with TinyCC's own for GCC's. The bundle has room for 128 files, the board's
    firmware and the fonts included."""
    found = {f'/lib/tcc/include/{path.name}': path for path in (tinycc/'include').glob('*.h')}
    listed = subprocess.run([tool('gcc'), *sdk.flags(), '-M', '-x', 'c', '-'], check=True, stdout=subprocess.PIPE,
                            input=''.join(f'#include <{name}>\n' for name in HEADERS), text=True).stdout
    # The SDK's own (time.h, limits.h) reach Newlib's through #include_next.
    folders = ((sdk.SDK/'include', 'include'), (sdk.SDK/'libc', 'include'), (SYSROOT/'include', 'newlib'))
    for path in map(Path, listed.replace('\\\n', ' ').split()[1:]):
        for folder, name in folders:
            if path.is_relative_to(folder):
                found[f'/lib/tcc/{name}/{path.relative_to(folder)}'] = path
    return found


def app_runtime(build, name, files, *flags, exports=()):
    """Link all of an app but its own code, for TinyCC to link that against: the SDK's startup, TLS
    and libraries, with these functions kept. Returns the program and its stripped copy."""
    linked, stripped = build/f'{name}.elf', build/f'{name}.runtime'
    objects = compile_files([APP/'app.c', *files], build/name, *sdk.flags(), '-Os', *sdk.OWN, *flags)
    run([tool('gcc'), *CPU, *objects, '-T', APP/'app.ld', *(f'-Wl,-u,{name}' for name in exports), '-o', linked,
         # Newlib's assertions then need no second, integer-only formatter.
         *sdk.link_flags(*(['--defsym=fiprintf=fprintf'] if exports else [])),
         '-lterminal', '-lgraphics', '-lgles', *sdk.link_libraries()], f'app-{name}')
    # Shell and the loader only use program headers. Dropping the section
    # table can save a whole page when Shell appends an app's code.
    subprocess.run([tool('strip'), '--strip-section-headers', '-o', stripped, linked], check=True)
    return linked, stripped


def exported():
    """The functions of a C app's runtime."""
    names = [*sdk.names(APP/'exports.list'), *gles.functions()]
    for header in ('sos2.h', 'sos2/terminal.h', 'sos2/gles.h', 'sos2/graphics.h'):
        names += re.findall(r'^\w+ ((?:term|gfx|sos2)_\w+)\(', (sdk.SDK/'include'/header).read_text(), re.M)
    return sorted(set(names))


def addresses(program, names):
    """Where these functions are in a program, as C initializers; the lowest bit marks ARM's Thumb code."""
    found = {}
    for line in subprocess.check_output([tool('readelf'), '-Ws', program], text=True).splitlines():
        fields = line.split()
        if len(fields) == 8 and fields[4] in ('GLOBAL', 'WEAK') and fields[6].isdigit() and fields[7] in names:
            found[fields[7]] = int(fields[1], 16)
    if missing := set(names) - found.keys():
        raise RuntimeError(f"{program} lacks {', '.join(sorted(missing))}")
    return ''.join(f'    {{"{name}", {address:#x}}},\n' for name, address in sorted(found.items()))


def reference():
    """The manual's chapters on apps, for Shell's agent."""
    manual, rabbit2 = (ROOT/'docs/manual.md').read_text(), (ROOT/'docs/rabbit2.md').read_text()
    manual = manual[manual.index('## Building and installing'):manual.index('## `<sos2/system.h>`')]
    return ''.join(f'static const char {name}[] = {json.dumps(text, ensure_ascii=False)};\n'
                   for name, text in (('c_reference', manual), ('rabbit_reference', rabbit2)))


def rabbit2(names):
    """These files of the Rabbit2 engine: Shell compiles scripts and runs the prompt's, an app's
    runtime reads what Shell compiled and has the graphics and the sound."""
    return [RABBIT2/f'{name}.c' for name in names.split()]


def build():
    """Build Shell and return its files."""
    build, tinycc, exports = sources.build('shell'), sources.tree('tinycc'), exported()
    c, c_runtime = app_runtime(build, 'c', [], exports=exports)
    _, rabbit2_runtime = app_runtime(
        build, 'rabbit2', rabbit2('vm core json bundle assets model platform gfx3d'),
        '-DRABBIT2_RUNTIME', '-isystem', ROOT/'third_party/stb')
    write_if_changed(build/'exports.inc', addresses(c, [*exports, 'term_stop']))
    write_if_changed(build/'reference.inc', reference())
    objects = [
        *compile_files([tinycc/'libtcc.c'], build, *sdk.flags(), '-Os', '-fno-strict-aliasing', f'-I{SHELL}',
                       '-Dopen=shell_tcc_open'),
        *compile_files([*sorted((SHELL/'agent').glob('*.cpp')), *sorted(HTTP.glob('*.cpp'))], build/'agent',
                       *sdk.flags(True), '-Os', '-std=c++23', *sdk.OWN, f'-I{build}', compiler='g++')]
    program = sdk.program('shell', [*sorted(SHELL.glob('*.c')), *rabbit2('vm compile core json prompt pack'),
                                    HTTP/'tls.c'],
                          ['terminal', 'graphics', 'mbedtls', 'mbedx509', 'mbedcrypto', 'nghttp2', 'brotlidec',
                           'brotlicommon', 'png', 'z'], folders=(tinycc, build), objects=objects, cxx=True)
    return {'/bin/shell': program, '/lib/tcc/COPYING': tinycc/'COPYING', '/lib/tcc/c.runtime': c_runtime,
            '/lib/tcc/rabbit2.runtime': rabbit2_runtime, **headers(tinycc)}
