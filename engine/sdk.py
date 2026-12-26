"""The SDK (sdk/) for the target architecture: Newlib, SOS2's runtime libraries, the C++
library, and how to compile and link programs with them. Linux's libraries are never
searched."""
import re
import shlex
import shutil
import subprocess

from engine import sources
from engine.arch import ARCH, CPU, JOBS, LIB, LINK, OUT, PROCESSOR, SYSROOT, TRIPLE, tool
from engine.steps import compile_files, configure, install, run, static_library
from tools.host import ROOT, digest, find_tool, write_if_changed

SDK = ROOT/'sdk'
ABI, FEATURES = SDK/'include/sos2/abi.h', SDK/'include/sos2/features.h'
LINKER_SCRIPT = OUT/'program.ld'
CODE = [*CPU, '-ffunction-sections', '-fdata-sections']
# For SOS2's own code: a quoted header is in the same folder or named by its path from one of these.
OWN = ['-Wall', '-Wextra', '-Werror',
       *(word for folder in (SDK, ROOT/'programs', ROOT/'third_party') for word in ('-iquote', str(folder)))]
# Threads take turns in the unwinder (sdk/runtime/start.c); ARM32's shares nothing.
UNWINDER = [] if ARCH == 'arm32' else ['--wrap=_Unwind_Find_FDE']


def includes(cxx=False):
    """The SDK's headers over Newlib's; with cxx, libstdc++'s first."""
    library = [f'{SYSROOT}/include/c++', f'{SYSROOT}/include/c++/{TRIPLE}'] if cxx else []
    system = [*library, f'{SDK}/libc', f'{SYSROOT}/include']
    return [f'--sysroot={SYSROOT}', f'-I{SDK}/include', *(word for path in system for word in ('-isystem', path)),
            '-include', str(FEATURES)]


def flags(cxx=False):
    """Compiler flags for programs and libraries."""
    return ['-O2', '-g', *CODE, *includes(cxx)]


def link_flags(*options):
    """Link a static program: the SDK's start code, memory layout and all of libsos2. options are
    extra linker options; link_libraries() goes last."""
    return ['-static', '-nostartfiles', '-T', str(LINKER_SCRIPT),
            '-Wl,' + ','.join(['-z', 'max-page-size=4096', '-z', 'noexecstack', '--gc-sections', *LINK, *UNWINDER,
                              *options]),
            f'-L{LIB}', '-Wl,--whole-archive', '-lsos2', '-Wl,--no-whole-archive']


def link_libraries(cxx=False):
    """Newlib and libgcc (with cxx, libstdc++ too), resolved as one group."""
    return ['-Wl,--start-group', *(['-lstdc++'] if cxx else []), '-lc', '-lm', '-lgcc',
            *([] if ARCH == 'arm32' else ['-lgcc_eh']), '-Wl,--end-group']


def newlib():
    build = sources.build('newlib')
    cflags = ' '.join(['-O2', '-g', *CODE, '-D__DYNAMIC_REENT__', '-include', str(ABI)])
    configure(build, [sources.tree('newlib')/'configure', f'--target={TRIPLE}', f'--prefix={SYSROOT.parent}',
                      '--disable-multilib', '--disable-nls', '--disable-newlib-supplied-syscalls',
                      '--enable-newlib-multithread', '--enable-newlib-retargetable-locking',
                      '--enable-newlib-io-long-long', '--disable-libgloss',
                      f'CFLAGS_FOR_TARGET={cflags}',
                      *(f'{name}_FOR_TARGET={tool(program)}' for name, program in (
                          ('CC', 'gcc'), ('GCC', 'gcc'), ('CXX', 'g++'), ('AR', 'ar'), ('AS', 'as'), ('LD', 'ld'),
                          ('NM', 'nm'), ('RANLIB', 'ranlib'), ('READELF', 'readelf'), ('OBJCOPY', 'objcopy'),
                          ('OBJDUMP', 'objdump'), ('STRIP', 'strip')))],
              'newlib-configure', digest(ABI))
    run(['make', f'-j{JOBS}', 'all-target-newlib'], 'newlib', build)
    install(['make', 'install-target-newlib'], 'newlib-install', build)
    # FreeBSD's, for compilers without C11's atomic types; it would hide GCC's own.
    (SYSROOT/'include/stdatomic.h').unlink(missing_ok=True)


def library(name, files, *options):
    """Compile source files as lib/libNAME.a."""
    static_library(LIB/f'lib{name}.a', compile_files(files, sources.build(name), *flags(), *options))


def unwinder():
    """libgcc_eh for the distro's compilers, whose own is a glibc build with glibc's object layouts
    in its lock, once and lookup calls. GCC's DWARF unwinder, single-threaded as bare-metal
    toolchains build it (sdk/runtime/start.c serialises lookups), comes before it in the sysroot.
    ARM32's toolchain unwinds with its own EHABI library."""
    if ARCH == 'arm32':
        return
    source, build = sources.tree('gcc'), sources.build('gcc')/'unwinder'
    # What a GCC build generates for libgcc, cut to what the unwinder reads;
    # -fbuilding-libgcc predefines the target's __LIBGCC_* values.
    generated = {
        'tconfig.h': '#define USED_FOR_TARGET\n',
        'tm.h': '#define DWARF2_DEBUGGING_INFO 1\n#include "defaults.h"\n',
        'auto-target.h': '', 'libgcc_tm.h': '',
        'md-unwind-support.h': '#include "aarch64/aarch64-unwind.h"\n' if ARCH == 'arm64' else '',
        'gthr-default.h': '#include "gthr-single.h"\n',
        'unwind.h': '#include "unwind-generic.h"\n'}
    files = [source/f'libgcc/{name}.c' for name in ('unwind-dw2', 'unwind-dw2-fde', 'unwind-c')]
    if ARCH == 'arm64':
        # AArch64's unwinder first turns SME's ZA state off (aarch64-unwind.h),
        # which SOS2 never turns on.
        generated['za_disable.c'] = \
            '__attribute__((visibility("hidden"))) void __libgcc_arm_za_disable(void) { }\n'
        files.append(build/'include/za_disable.c')
    for name, text in generated.items():
        write_if_changed(build/'include'/name, text)
    static_library(LIB/'libgcc_eh.a', compile_files(
        files, build, '-O2', '-g', *CODE, '-fbuilding-libgcc', '-DIN_LIBGCC2', '-fexceptions', '-Dinhibit_libc',
        '-isystem', SYSROOT/'include', '-I', build/'include',
        *(f'-I{source}/{folder}' for folder in ('libgcc', 'libgcc/config', 'gcc', 'include'))))


def linker_script(source, output):
    """Fill in one of the SDK's linker scripts with the numbers of user_abi.h, without the suffixes
    that only C knows."""
    text = subprocess.run([tool('gcc'), *CPU, '-E', '-P', '-x', 'assembler-with-cpp', f'-I{SDK}/include', source],
                          check=True, stdout=subprocess.PIPE, text=True).stdout
    write_if_changed(output, re.sub(r'\b(0x[0-9a-fA-F]+|[0-9]+)[uU]?[lL]*\b', r'\1', text))


def names(path):
    """The functions a list in the SDK names, in order; those after a line [arch ...] are for these
    architectures alone."""
    found, ours = [], True
    for line in path.read_text().splitlines():
        line = line.split('#', 1)[0].strip()
        if line.startswith('['):
            ours = ARCH in line.strip('[]').split()
        elif ours:
            found += line.split()
    if len(set(found)) != len(found):
        raise RuntimeError(f'{path} names a function twice')
    return found


def build():
    """The C SDK. libsos2 is part of every program, which links all of it."""
    newlib()
    linker_script(SDK/'runtime/program.ld', LINKER_SCRIPT)
    # C++ exceptions pass through the functions that call back (pthread_once).
    library('sos2', sorted((SDK/'runtime').glob('*.[cS]')), *OWN, '-fexceptions')
    library('graphics', [SDK/'graphics/graphics.c'], *OWN)
    library('terminal', sorted((SDK/'terminal').glob('*.c')), *OWN)
    unwinder()


def configure_variables(cxx=False):
    """What GNU configure scripts read. Their tests link programs, so the SDK's options are there."""
    options = ''.join(f',{option}' for option in [*LINK, *UNWINDER])
    return dict(CC=tool('gcc'), CXX=tool('g++'), AR=tool('ar'), RANLIB=tool('ranlib'),
                LDFLAGS=f'-nostartfiles -Wl,-T,{LINKER_SCRIPT}{options} -L{LIB}',
                LIBS=' '.join(['-Wl,--whole-archive', '-lsos2', '-Wl,--no-whole-archive', *link_libraries(cxx)]))


def host_triple():
    """The computer's own triple, by which configure scripts know that they cross-compile."""
    return subprocess.check_output(['gcc', '-dumpmachine'], text=True).strip()


def libstdcxx():
    source, build = sources.tree('gcc'), sources.build('gcc')/'libstdcxx'
    write_if_changed(build.parent/'libgcc/gthr-default.h', (source/'libgcc/gthr-posix.h').read_text())
    text = shlex.join(flags())
    variables = configure_variables() | dict(CFLAGS=text, CXXFLAGS=text, CPPFLAGS=text)
    variables['LDFLAGS'] = '-nodefaultlibs ' + variables['LDFLAGS']
    configure(build, [source/'libstdc++-v3/configure', f'--build={host_triple()}', f'--host={TRIPLE}',
                      f'--target={TRIPLE}', f'--prefix={SYSROOT.parent}', f'--libdir={LIB}',
                      f'--with-gxx-include-dir={SYSROOT}/include/c++', '--disable-shared', '--disable-multilib',
                      '--disable-nls', '--disable-libstdcxx-pch', '--disable-libstdcxx-verbose',
                      '--enable-libstdcxx-threads', '--enable-libstdcxx-time=yes', '--with-newlib'],
              'libstdcxx-configure', digest(FEATURES), digest(source/'libstdc++-v3/configure'), **variables)
    run(['make', f'-j{JOBS}'], 'libstdcxx', build, **variables)
    install(['make', 'install'], 'libstdcxx-install', build, **variables)


def cmake(build, source, options, label):
    """Configure a build with CMake for SOS2 programs."""
    toolchain = OUT/'toolchain.cmake'
    text = '\n'.join([
        '# Generated by engine/sdk.py: SOS2 programs with CMake.',
        'set(CMAKE_SYSTEM_NAME Generic)',
        f'set(CMAKE_SYSTEM_PROCESSOR {PROCESSOR})',
        *(f'set(CMAKE_{language}_COMPILER "{tool(name)}")'
          for language, name in (('C', 'gcc'), ('CXX', 'g++'), ('ASM', 'gcc'))),
        f'set(CMAKE_SYSROOT "{SYSROOT}")',
        'set(CMAKE_FIND_ROOT_PATH "${CMAKE_SYSROOT}")',
        *(f'set(CMAKE_FIND_ROOT_PATH_MODE_{what} {mode})' for what, mode in (
            ('PROGRAM', 'NEVER'), ('LIBRARY', 'ONLY'), ('INCLUDE', 'ONLY'), ('PACKAGE', 'ONLY'))),
        *(f'set(ENV{{PKG_CONFIG_{name}}} "{value}")' for name, value in (
            ('LIBDIR', LIB/'pkgconfig'), ('PATH', ''), ('SYSROOT_DIR', SYSROOT))),
        *(f'set(CMAKE_{language}_FLAGS_INIT "{" ".join([*CODE, *includes(language == "CXX")])}")\n'
          f'set(CMAKE_{language}_STANDARD_LIBRARIES "{" ".join(link_libraries(language == "CXX"))}")'
          for language in ('C', 'CXX')),
        f'set(CMAKE_EXE_LINKER_FLAGS_INIT "{" ".join(link_flags())}")',
        'set(SOS2_NATIVE_TARGET TRUE)',
        f'set(SOS2_ROOT "{ROOT}")',
        f'set(SOS2_LINKER_SCRIPT "{LINKER_SCRIPT}")',
        # Every program has threads; FindThreads would try pthread_cancel() and pthread_atfork() too.
        'set(CMAKE_HAVE_LIBC_PTHREAD TRUE)', ''])
    write_if_changed(toolchain, text)
    # CMake keeps its first configure's flags in its cache.
    configure(build, ['cmake', '--fresh', '-S', source, '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                      f'-DCMAKE_TOOLCHAIN_FILE={toolchain}', *(f'-D{name}={value}' for name, value in options.items())],
              label, text, keep=True)


def meson(build, source, options, *inputs, c_flags=None, cxx_flags=None, linking=None, pkg_config=None):
    """Configure a build with Meson for SOS2 programs; returns Meson. inputs are other texts the
    configuration follows."""
    program = find_tool('meson')
    if not program or not shutil.which('ninja'):
        raise RuntimeError('Install the host build dependencies: meson and ninja')
    # Bare-metal GCC rejects -pthread, which Meson adds for threads; SOS2's
    # programs always have threads.
    wrappers = {name: OUT/f'meson/{name}' for name in ('gcc', 'g++')}
    for name, wrapper in wrappers.items():
        write_if_changed(wrapper, '#!/bin/sh\nfor argument do shift; [ "$argument" = -pthread ] || '
                         f'set -- "$@" "$argument"; done\nexec {shlex.quote(tool(name))} "$@"\n')
    linking = linking or link_flags()
    sections = {
        'binaries': {'c': str(wrappers['gcc']), 'cpp': str(wrappers['g++']), 'ar': tool('ar'), 'strip': tool('strip'),
                     'pkg-config': 'pkg-config'},
        'properties': dict(pkg_config_libdir=str(pkg_config or LIB/'pkgconfig'), sys_root=str(SYSROOT),
                           needs_exe_wrapper=True),
        'built-in options': dict(
            c_args=c_flags or flags(), cpp_args=cxx_flags or flags(True),
            c_link_args=linking + link_libraries(), cpp_link_args=linking + link_libraries(True)),
        'host_machine': dict(system='sos2', cpu_family='x86' if ARCH == 'x86' else PROCESSOR, cpu=PROCESSOR,
                             endian='little')}
    # Meson reads strings and their lists as Python writes them.
    text = '\n'.join(f'[{name}]\n' + ''.join(f"{key} = {'true' if value is True else repr(value)}\n"
                                             for key, value in values.items()) for name, values in sections.items())
    cross = OUT/f'meson/{build.name}.ini'
    write_if_changed(cross, text)
    # A missing optional library stays missing: Meson would download some.
    configure(build, [program, 'setup', build, source, '--cross-file', cross, '--wrap-mode=nodownload', *options],
              f'{build.name}-configure', text, *inputs)
    return program


def program(name, files, libraries, *, folders=(), objects=(), cxx=False):
    """Link an SDK program of C files and these objects, and strip it; returns it."""
    build = sources.build(name)
    objects = [*compile_files(files, build, *flags(), *OWN, *(f'-I{folder}' for folder in folders)), *objects]
    linked, stripped = build/f'{name}.elf', build/name
    run([tool('gcc'), *CPU, *objects, '-o', linked, *link_flags(), *(f'-l{library}' for library in libraries),
         *link_libraries(cxx)], f'{name}-link')
    subprocess.run([tool('strip'), '--strip-unneeded', '-o', stripped, linked], check=True)
    return stripped
