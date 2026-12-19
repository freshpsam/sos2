#!/usr/bin/env python3
"""Rebuild portable C/C++ libraries for the native SOS2 ABI of the target
architecture (tools/arch.py).

Only the fetch commands access the network. Linux target libraries are never searched.
"""
import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import arch
from host_tools import find_tool
from native_sources import copy_if_changed, digest, download, run_logged, source_tree, write_if_changed

ROOT=Path(__file__).resolve().parents[1]
BASE=ROOT/('build/native-toolchain'+arch.SUFFIX)
# Pinned archives are the same for every architecture: one folder holds them.
DOWNLOADS=ROOT/'build/native-toolchain/downloads'
INSTALL=BASE/'install'
SYSROOT=INSTALL/arch.TRIPLE
CPU=arch.CPU
FLAGS=' '.join(['-O2','-g',*CPU,'-D__DYNAMIC_REENT__','-ffunction-sections','-fdata-sections',
                '-include',str(ROOT/'sdk/include/sos2/abi.h')])
LOCK=ROOT/'tools/browser/native-runtime.lock.json'
# libgcc, then where the distro's GCC builds (tools/system_tools.py) SOS2's
# unwinder (unwind()), which ARM32's bare-metal libgcc holds itself.
LIBGCC=arch.LIBGCC


def records(): return json.loads(LOCK.read_text())['sources']


@contextmanager
def preserve_headers():
    # Upstream installers may overwrite headers (including generic/CPU-specific
    # overlays) even when the final contents do not change. Keep those mtimes
    # stable without suppressing dependency tracking for actual header changes.
    before={path:(digest(path),path.stat()) for path in (SYSROOT/'include').rglob('*') if path.is_file()}
    try:
        yield
    finally:
        for path,(checksum,info) in before.items():
            if path.is_file() and path.stat().st_mtime_ns!=info.st_mtime_ns and digest(path)==checksum:
                os.utime(path,ns=(info.st_atime_ns,info.st_mtime_ns))


def sources(*names, fetch=False):
    """Prepare the named sources, or all pinned archives when no names are given."""
    for record in records():
        if names and record['name'] not in names:
            continue
        path=DOWNLOADS/record['url'].rsplit('/',1)[1]
        if fetch: download(record['url'],path,record['sha256'])
        else:
            directory = record.get('directory', path.name.removesuffix('.tar.gz').removesuffix('.tar.xz'))
            source_tree(path, BASE/'src'/directory, record['sha256'], flat=record.get('flat', False))


def run(command,directory,label,env=None):
    directory.mkdir(parents=True,exist_ok=True)
    run_logged(command,BASE/(label+'.log'),'Native runtime',directory,env)


def host_triple():
    try:
        triple = subprocess.check_output(['gcc', '-dumpmachine'], text=True).strip()
        if triple:
            return triple
    except (OSError, subprocess.CalledProcessError):
        pass
    return 'x86_64-pc-linux-gnu'


def newlib(jobs):
    sources('newlib')
    build=BASE/'newlib-build'; source=BASE/'src/newlib-4.6.0.20260123'
    options=[str(source/'configure'),'--target='+arch.TRIPLE,'--prefix='+str(INSTALL),
        '--disable-multilib','--disable-nls','--disable-newlib-supplied-syscalls',
        '--enable-newlib-multithread','--enable-newlib-retargetable-locking',
        '--enable-newlib-io-long-long',
        '--disable-libgloss','CFLAGS_FOR_TARGET='+FLAGS]
    # Newlib's top-level configure does not consume ARM32_PREFIX/ARM64_PREFIX.
    # Pass the tools explicitly; keeping them in options also invalidates the
    # configuration stamp when the selected toolchain changes.
    options += [name+'_FOR_TARGET='+arch.tool(tool) for name,tool in (
        ('CC','gcc'),('GCC','gcc'),('CXX','g++'),('AR','ar'),('AS','as'),('LD','ld'),
        ('NM','nm'),('RANLIB','ranlib'),('READELF','readelf'),('OBJCOPY','objcopy'),
        ('OBJDUMP','objdump'),('STRIP','strip'))]
    signature=hashlib.sha256(json.dumps([options,digest(ROOT/'sdk/include/sos2/abi.h')]).encode()).hexdigest()
    stamp=build/'.sos2-config'
    if not stamp.exists() or stamp.read_text().strip()!=signature:
        if build.exists():shutil.rmtree(build)
        run(options,build,'newlib-configure'); stamp.write_text(signature+'\n')
    run(['make','-j'+str(jobs),'all-target-newlib'],build,'newlib-build')
    with preserve_headers():run(['make','install-target-newlib'],build,'newlib-install')
    print('Native Newlib:',SYSROOT,flush=True)


def sdk_includes(cxx=False):
    """The SDK, kernel ABI, libc overlay and sysroot headers; with cxx, libstdc++'s first."""
    library=['-isystem',str(SYSROOT/'include/c++/14.2.0'),'-isystem',str(SYSROOT/'include/c++/14.2.0'/arch.TRIPLE)] if cxx else []
    return ['--sysroot='+str(SYSROOT),'-I'+str(ROOT/'sdk/include'),'-I'+str(ROOT/'include'),
        *library,'-isystem',str(ROOT/'sdk/libc'),'-isystem',str(SYSROOT/'include'),
        '-include',str(ROOT/'sdk/include/sos2/features.h')]


def sdk_flags():
    """Compiler flags for SDK code (the runtime libraries, libsos2 and apps)."""
    return FLAGS.split()+sdk_includes()


def link_flags(*options):
    """Link a static SOS2 program: the SDK's start code, memory layout and all of
    libsos2. options are extra linker options; link_libraries() goes last."""
    return ['-static','-nostartfiles','-T',str(arch.LINKER_SCRIPT),
        '-Wl,'+','.join(['-z','max-page-size=4096','-z','noexecstack','--gc-sections',*arch.LINK,*options]),
        '-L'+str(SYSROOT/'lib'),'-Wl,--whole-archive',str(BASE/'sdk/libsos2.a'),'-Wl,--no-whole-archive']


def link_libraries(cxx=False):
    """Newlib and libgcc (with cxx, libstdc++ too), resolved as one group."""
    return ['-Wl,--start-group',*(['-lstdc++'] if cxx else []),'-lc','-lm',*LIBGCC,'-Wl,--end-group']


def meson_cross(base,c_args,cpp_args,linking,pkg_config_libdir):
    """A meson cross file for SOS2 programs, base/cross-sos2.ini, with its
    compiler wrappers in base/bin. linking leads both languages' link
    arguments; link_libraries() follows it."""
    # Bare-metal GCC rejects -pthread, which meson adds for threads; SOS2
    # programs always have threads.
    for name in ('gcc','g++'):
        write_if_changed(base/'bin'/(arch.TRIPLE+'-'+name),'#!/bin/sh\nfor argument do shift; [ "$argument" = -pthread ] || '
                         'set -- "$@" "$argument"; done\nexec '+shlex.quote(arch.tool(name))+' "$@"\n',0o755)

    def array(values):
        return '['+', '.join("'"+str(v).replace('\\','\\\\').replace("'","\\'")+"'" for v in values)+']'
    cross=base/'cross-sos2.ini'
    write_if_changed(cross,'\n'.join([
        '[binaries]','c = '+array([base/'bin'/(arch.TRIPLE+'-gcc')])[1:-1],
        'cpp = '+array([base/'bin'/(arch.TRIPLE+'-g++')])[1:-1],
        'ar = '+array([arch.tool('ar')])[1:-1],'strip = '+array([arch.tool('strip')])[1:-1],"pkg-config = 'pkg-config'",'',
        '[properties]','needs_exe_wrapper = true','pkg_config_libdir = '+array([pkg_config_libdir])[1:-1],
        'sys_root = '+array([SYSROOT])[1:-1],'',
        '[built-in options]','c_args = '+array(c_args),'cpp_args = '+array(cpp_args),
        'c_link_args = '+array(linking+link_libraries()),'cpp_link_args = '+array(linking+link_libraries(True)),'',
        '[host_machine]',"system = 'sos2'","cpu_family = '"+arch.MESON_CPU[0]+"'","cpu = '"+arch.MESON_CPU[1]+"'",
        "endian = 'little'",'']))
    return cross


def meson_setup(build,source,cross,options,run,*inputs):
    """Sets build up from source with meson and the cross file, afresh only
    when the options, the cross file or the inputs (other texts the setup
    follows) changed. run(command) runs meson's setup; returns meson."""
    meson=find_tool('MESON','meson')
    if not meson or not shutil.which('ninja'):raise RuntimeError('Install the host build dependencies: meson and ninja')
    signature=hashlib.sha256(json.dumps([options,cross.read_text(),*inputs]).encode()).hexdigest()
    stamp=build/'.sos2-config'
    if not stamp.exists() or stamp.read_text().strip()!=signature:
        shutil.rmtree(build,ignore_errors=True)
        run([meson,'setup',str(build),str(source),'--cross-file',str(cross),*options])
        stamp.write_text(signature+'\n')
    return meson


def program_sources(directory):
    sources = sorted(directory.rglob('*.c'))
    if not sources:
        raise RuntimeError(f'{directory}: no C sources')
    return sources


def build_program(directory, out, libraries, *, includes=(), extra_inputs=(), cxx=False):
    """Link an SDK C program, optionally with C++ objects, and strip its ELF."""
    for library in [*libraries, 'graphics']:
        if not re.fullmatch(r'[a-z0-9_]+', library) or not (SYSROOT/'lib'/f'lib{library}.a').is_file():
            raise RuntimeError(f'{directory}: SDK library {library!r} is unavailable for {arch.ARCH}')
    out.mkdir(parents=True, exist_ok=True)
    linked, stripped = out/'program.elf', out/'program'
    subprocess.run([arch.tool('gcc'), *sdk_flags(), '-Wall', '-Wextra', '-Werror',
                    *[f'-I{path}' for path in includes], *program_sources(directory), *extra_inputs,
                    '-o', linked, *link_flags(),
                    *[f'-l{library}' for library in libraries], '-lgraphics', *link_libraries(cxx)],
                   cwd=ROOT, check=True)
    subprocess.run([arch.tool('strip'), '--strip-unneeded', '-o', stripped, linked], check=True)
    return stripped


def sdk():
    if not (SYSROOT/'lib/libc.a').exists(): raise RuntimeError('Build native Newlib first')
    build=BASE/'sdk';build.mkdir(parents=True,exist_ok=True)
    objects=[]
    for filename in ('start.S','start.c','system.c','threads.c','semaphore.c','inet.c','memory.c','network.c'):
        output=build/(filename+'.o');objects.append(str(output))
        extra=['-fexceptions'] if filename=='threads.c' else []
        run([arch.tool('gcc'),*sdk_flags(),*extra,'-Wall','-Wextra','-Werror=implicit-function-declaration',
             '-c',str(ROOT/'sdk/runtime'/filename),'-o',str(output)],build,'sdk-'+filename)
    # A fresh archive: ar rcs keeps the members of sources no longer listed,
    # and every program links all of libsos2.
    archive=build/'libsos2.a';archive.unlink(missing_ok=True)
    run([arch.tool('ar'),'rcs',str(archive),*objects],build,'sdk-archive')
    sdk_library('terminal', ROOT/'sdk/terminal/terminal.c', ROOT/'sdk/terminal/readline.c')
    sdk_library('graphics', ROOT/'kernel/graphics.c')


def sdk_library(name, *sources):
    """Compile shared user-space support once for all programs using this SDK."""
    build = BASE/'sdk'
    objects = []
    for source in sources:
        output = build/(source.stem+'.o')
        run([arch.tool('gcc'), *sdk_flags(), '-Wall', '-Wextra', '-Werror', '-c', str(source),
             '-o', str(output)], build, 'sdk-'+source.stem)
        objects.append(str(output))
    archive = SYSROOT/'lib'/f'lib{name}.a'
    archive.unlink(missing_ok=True)
    run([arch.tool('ar'), 'rcs', str(archive), *objects], build, 'sdk-'+name+'-archive')


def prepare_c_sdk(jobs):
    """Prepare the selected compiler's SDK once across concurrent builds."""
    build = BASE/'sdk'
    build.mkdir(parents=True, exist_ok=True)
    stamp = build/'.c-sdk-ready'
    compiler = arch.tool('gcc') + '\n'
    inputs = [Path(__file__), arch.SETTINGS, ROOT/'tools/arch.py', ROOT/'tools/system_tools.py', LOCK, ROOT/'kernel/graphics.c',
              ROOT/'kernel/font_outlines.h', ROOT/'include/kernel_graphics.h',
              ROOT/'include/user_abi.h']
    for directory in ('include', 'libc', 'runtime', 'terminal'):
        inputs.extend(path for path in (ROOT/'sdk'/directory).rglob('*') if path.is_file())
    libraries = [build/'libsos2.a', *(SYSROOT/'lib'/name for name in ('libc.a', 'libterminal.a', 'libgraphics.a'))]
    if arch.ARCH != 'arm32':
        libraries.append(SYSROOT/'lib/libgcc_eh.a')
    with (build/'.c-sdk.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if stamp.is_file() and stamp.read_text() == compiler and all(lib.is_file() for lib in libraries):
            ready = stamp.stat().st_mtime_ns
            if all(path.stat().st_mtime_ns <= ready for path in inputs):
                return
        stamp.unlink(missing_ok=True)
        newlib(jobs)
        sdk()
        unwind()
        stamp.write_text(compiler)


def unwind():
    """SOS2's unwinder, libgcc_eh.a, for the distro compilers (tools/
    system_tools.py): theirs is a glibc build, whose lock, once and lookup
    calls take glibc's object layouts. GCC 14.2's DWARF unwinder, single-
    threaded as bare-metal toolchains build it (sdk/runtime/start.c
    serialises lookups), shadows it from the sysroot. ARM32's toolchain
    unwinds with its own EHABI library."""
    if arch.ARCH=='arm32': return
    sources('gcc')
    source=BASE/'src/gcc-14.2.0';build=BASE/'unwind';include=build/'include'
    include.mkdir(parents=True,exist_ok=True)
    # What a GCC build generates for libgcc, cut to what the unwinder reads;
    # -fbuilding-libgcc predefines the target's __LIBGCC_* values.
    headers={'tconfig.h':'#define USED_FOR_TARGET\n',
             'tm.h':'#define DWARF2_DEBUGGING_INFO 1\n#include "defaults.h"\n',
             'auto-target.h':'','libgcc_tm.h':'',
             'md-unwind-support.h':'#include "aarch64/aarch64-unwind.h"\n' if arch.ARM64 else '',
             'gthr-default.h':(source/'libgcc/gthr-single.h').read_text(),
             'unwind.h':(source/'libgcc/unwind-generic.h').read_text()}
    # AArch64's unwinder first turns SME's ZA state off (aarch64-unwind.h),
    # which libgcc's __arm_za_disable.S skips where the CPU has no SME: SOS2
    # runs no SME code.
    inputs=[source/'libgcc'/(name+'.c') for name in ('unwind-dw2','unwind-dw2-fde','unwind-c')]
    if arch.ARM64:
        headers['za_disable.c']='__attribute__((visibility("hidden"))) void __libgcc_arm_za_disable(void) { }\n'
        inputs.append(include/'za_disable.c')
    for name,content in headers.items(): write_if_changed(include/name,content)
    objects=[]
    for path in inputs:
        output=build/(path.stem+'.o');objects.append(str(output))
        run([arch.tool('gcc'),'-O2','-g',*CPU,'-ffunction-sections','-fdata-sections','-fbuilding-libgcc',
             '-DIN_LIBGCC2','-fexceptions','-Dinhibit_libc','-isystem',str(SYSROOT/'include'),'-I',str(include),
             *[item for directory in ('libgcc','libgcc/config','gcc','include') for item in ('-I',str(source/directory))],
             '-c',str(path),'-o',str(output)],build,'unwind-'+path.stem)
    archive=SYSROOT/'lib/libgcc_eh.a';archive.unlink(missing_ok=True)
    run([arch.tool('ar'),'rcs',str(archive),*objects],build,'unwind-archive')


def libstdcxx(jobs):
    sources('gcc')
    source=BASE/'src/gcc-14.2.0';build=BASE/'libstdcxx-build'
    # The installed bare-metal compiler reports "single". Select the upstream
    # POSIX gthread implementation explicitly for our native pthread library.
    configure=source/'libstdc++-v3/configure'
    original="target_thread_file=`$CXX -v 2>&1 | sed -n 's/^Thread model: //p'`"
    replacement='target_thread_file=posix # SOS2 native pthreads'
    content=configure.read_text()
    if content.count(original)==2: content=content.replace(original,replacement)
    elif content.count(replacement)!=2: raise RuntimeError('Unexpected libstdc++ thread selection')
    # Newlib's branch declares TLS for RTEMS alone. SOS2 has it (sdk/runtime/
    # threads.c: native on ARM32, emulated on AArch64), and without it every
    # std::call_once, done or not, locks one global mutex and builds a
    # std::function: 1-2% of YouTube's main thread on the Nexus 5.
    original_tls='    $as_echo "#define HAVE_MEMALIGN 1" >>confdefs.h\n'
    replacement_tls=original_tls+'    $as_echo "#define HAVE_TLS 1" >>confdefs.h # SOS2 TLS\n'
    if content.count(replacement_tls)!=1:
        if content.count(original_tls)!=1: raise RuntimeError('Unexpected libstdc++ newlib configuration')
        content=content.replace(original_tls,replacement_tls)
    # The libraries go to the sysroot's lib, where links look first, never to
    # a multilib directory beside it: x86's compiler, gcc -m32, would name
    # ../lib32, leaving links the distro's 32-bit libstdc++ for glibc.
    original_lib='    multi_os_directory=`$CXX -print-multi-os-directory`\n'
    replacement_lib='    multi_os_directory=. # SOS2: the sysroot\'s own lib\n'
    if content.count(replacement_lib)!=1:
        if content.count(original_lib)!=1: raise RuntimeError('Unexpected libstdc++ library directory selection')
        content=content.replace(original_lib,replacement_lib)
    if content!=configure.read_text(): configure.write_text(content)
    (BASE/'libgcc').mkdir(exist_ok=True)
    copy_if_changed(source/'libgcc/gthr-posix.h',BASE/'libgcc/gthr-default.h')
    flags=shlex.join(sdk_flags()+['-DGTHREAD_USE_WEAK=0','-D_GLIBCXX_GTHREAD_USE_WEAK=0'])
    env=os.environ.copy()
    env.update(CC=arch.tool('gcc'),CXX=arch.tool('g++'),AR=arch.tool('ar'),RANLIB=arch.tool('ranlib'),
               CFLAGS=flags,CXXFLAGS=flags,CPPFLAGS=flags,
               LDFLAGS='-nodefaultlibs -nostartfiles -Wl,-T,'+str(arch.LINKER_SCRIPT)+' -L'+str(SYSROOT/'lib')+' -L'+str(BASE/'sdk')+
                       (' -Wl,'+','.join(arch.LINK) if arch.LINK else ''),
               LIBS=' '.join(['-Wl,--whole-archive','-lsos2','-Wl,--no-whole-archive',*link_libraries()]))
    options=[str(configure),'--build='+host_triple(),'--host='+arch.TRIPLE,'--target='+arch.TRIPLE,
        '--prefix='+str(INSTALL),'--libdir='+str(SYSROOT/'lib'),'--with-gxx-include-dir='+str(SYSROOT/'include/c++/14.2.0'),
        '--disable-shared','--disable-multilib','--disable-nls','--disable-libstdcxx-pch','--disable-libstdcxx-verbose',
        '--enable-libstdcxx-threads','--enable-libstdcxx-time=yes','--with-newlib']
    signature=hashlib.sha256(json.dumps([options,flags,arch.prefix(),env['LDFLAGS'],digest(ROOT/'sdk/include/sos2/features.h'),'clean-config-v2','tls','libdir']).encode()).hexdigest();stamp=build/'.sos2-config'
    if not stamp.exists() or stamp.read_text().strip()!=signature:
        if build.exists():shutil.rmtree(build)
        run(options,build,'libstdcxx-configure',env);stamp.write_text(signature+'\n')
    run(['make','-j'+str(jobs)],build,'libstdcxx-build',env)
    with preserve_headers():run(['make','install'],build,'libstdcxx-install',env)
    print('Native C++ library:',SYSROOT/'lib/libstdc++.a',flush=True)


# The browser's ICU data for SOS2's language, English. Whole, it takes 33 MB,
# a quarter of the engine; trimmed, 4.7 MB. Kept: Unicode properties,
# normalization and IDNA, the break rules, time zones and the other
# supplemental data; the converters WebKit's TextCodecICU decodes with
# (WebCore/PAL/pal/text/TextCodecICU.cpp, by the names ICU 78 gives them) but
# EUC-TW's, and those its own CJK decoders build their tables from
# (WebCore/PAL/pal/text/EncodingTables.cpp); and in every locale tree, the
# break rules' included, the data of root and English, which its index then
# lists alone. Dropped: transliteration, spelled-out numbers, the word
# dictionaries (Chinese and Japanese, Southeast Asian), the line rules of
# Chinese and Japanese and the sentence rules of Greek, whose locales go, the
# other converters and locales; dates, numbers and collation in other
# languages fall back to the root locale's, and text in EUC-TW decodes to
# nothing. English alone keeps the Nexus 5's system within its 22 MiB boot
# partition (docs/nexus5.md).
ICU_LOCALES={'root','en','en_001','en_US','en_US_POSIX'}
ICU_DROPPED_ITEMS={'brkitr/burmesedict.dict','brkitr/cjdict.dict','brkitr/khmerdict.dict',
    'brkitr/laodict.dict','brkitr/thaidict.dict','brkitr/line_cj.brk','brkitr/line_loose_cj.brk',
    'brkitr/line_loose_phrase_cj.brk','brkitr/line_normal_cj.brk',
    'brkitr/line_normal_phrase_cj.brk','brkitr/line_phrase_cj.brk','brkitr/sent_el.brk'}
ICU_CONVERTERS={'ibm-912_P100-1995','ibm-914_P100-1995','ibm-915_P100-1995','iso-8859_10-1998',
    'ibm-921_P100-1995','iso-8859_14-1998','ibm-923_P100-1998','ibm-878_P100-1996','macos-0_2-10.2',
    'ibm-5346_P100-1998','ibm-5347_P100-1998','ibm-5350_P100-1998','ibm-9448_X100-2005',
    'ibm-5354_P100-1998','macos-7_3-10.2','macos-6_2-10.4','macos-29-10.2','macos-35-10.2',
    # EncodingTables.cpp's EUC-JP, Big-5 and windows-949 (the last two extend
    # IBM tables, which they load), and gb18030: 0.6 MB.
    'euc-jp-2007','windows-950-2000','ibm-1373_P100-2002','windows-949-2000',
    'ibm-1363_P11B-1998','gb18030-2022'}
ICU_LOCALE_TREES=('','brkitr/','coll/','curr/','lang/','region/','unit/','zone/')
ICU_DROPPED_TREES=('rbnf/','translit/')


def trim_icu_data():
    """Replace the installed libicudata.a with the trimmed data, built once
    per input and copied with its own time, so the engine relinks only when
    the data changes."""
    import re
    built=sorted((BASE/'icu-build/data/out/tmp').glob('icudt*l.dat'))
    if len(built)!=1: raise RuntimeError('ICU data: expected one icudt*l.dat in the ICU build')
    data=built[0];entry=data.stem[:-1];host=BASE/'icu-host/bin';work=BASE/'icu-trim'
    library=work/'libicudata.a';stamp=work/'.sos2-trim'
    signature=hashlib.sha256(json.dumps([digest(data),sorted(ICU_LOCALES),sorted(ICU_CONVERTERS),
        sorted(ICU_DROPPED_ITEMS),ICU_LOCALE_TREES,ICU_DROPPED_TREES,CPU,arch.prefix()]).encode()).hexdigest()
    if not (library.exists() and stamp.exists() and stamp.read_text().strip()==signature):
        if work.exists():shutil.rmtree(work)
        (work/'bundles').mkdir(parents=True)
        def tool(name,*args,directory=work):
            return subprocess.run([str(host/name),*map(str,args)],cwd=directory,check=True,capture_output=True,text=True).stdout
        items=tool('icupkg','-l',data).split()
        missing=sorted(name for name in ICU_CONVERTERS if name+'.cnv' not in items)
        if missing:raise RuntimeError('ICU data has no converter '+', '.join(missing))
        indexes=[tree+'res_index.res' for tree in ICU_LOCALE_TREES]
        locale=re.compile(r'(?:[a-z]{2,3}(?:_[A-Za-z0-9]*)*|root)\.res')
        removed=[]
        for item in items:
            tree=item[:item.rfind('/')+1];name=item[len(tree):]
            if tree in ICU_DROPPED_TREES or item in ICU_DROPPED_ITEMS or (
                    item.endswith('.cnv') and item[:-4] not in ICU_CONVERTERS) or (
                    tree in ICU_LOCALE_TREES and item not in indexes and locale.fullmatch(name) and
                    name[:-4] not in ICU_LOCALES):
                removed.append(item)
        # The bundles naming what goes are rewritten from derb's dumps: each
        # index keeps only the locales left, with the nofallback flag the
        # dump loses (without it ICU would look for a parent), and the break
        # rules' root forgets the dropped dictionaries and rules.
        dropped=[item[len('brkitr/'):] for item in ICU_DROPPED_ITEMS]
        rewritten=indexes+['brkitr/root.res']
        (work/'rewritten.lst').write_text('\n'.join(rewritten)+'\n')
        tool('icupkg','-x','rewritten.lst','-d','bundles',data)
        for bundle in rewritten:
            folder=work/'bundles'/bundle[:bundle.rfind('/')+1];name=bundle[bundle.rfind('/')+1:-len('.res')]
            tool('derb','-s',folder,'-d',folder,name+'.res')
            text=(folder/(name+'.txt')).read_text()
            if name=='res_index':
                text=text.replace('res_index{','res_index:table(nofallback){',1)
                lines=[line for line in text.splitlines() if not (
                    m:=re.fullmatch(r'\s+([A-Za-z0-9_]+) \{ "" \}',line)) or m.group(1) in ICU_LOCALES]
            else:
                lines=[line for line in text.splitlines() if not any(item in line for item in dropped)]
            (folder/(name+'.txt')).write_text('\n'.join(lines)+'\n')
            tool('genrb','-s',folder,'-d',folder,name+'.txt')
        # One pass: the rewritten bundles replace their originals, whose
        # dependents would otherwise be orphaned between removal and adding.
        (work/'removed.lst').write_text('\n'.join(removed)+'\n')
        tool('icupkg','-r','removed.lst','-a','rewritten.lst','-s','bundles',data,data.name)
        # An assembly listing of the data, which needs neither ICU's headers
        # nor the C library's to build.
        tool('genccode','-a','gcc','-e',entry,'-d',work,data.name)
        source=work/(data.stem+'_dat.S');object_file=source.with_suffix('.o')
        subprocess.run([arch.tool('gcc'),*CPU,'-c',str(source),'-o',str(object_file)],check=True)
        subprocess.run([arch.tool('ar'),'rcsD',str(library),str(object_file)],check=True)
        stamp.write_text(signature+'\n')
    shutil.copy2(library,SYSROOT/'lib/libicudata.a')
    print('Native ICU data, trimmed:',(work/data.name).stat().st_size,'bytes',flush=True)


def icu(jobs):
    sources('icu');source=BASE/'src/icu/source';host=BASE/'icu-host';build=BASE/'icu-build'
    copy_if_changed(ROOT/'tools/browser/icu-sos2.mk',source/'config/mh-sos2')
    common=['--disable-shared','--enable-static','--disable-tests','--disable-samples','--disable-extras','--disable-dyload']
    if not (host/'config.status').exists():
        run([str(source/'configure'),'--prefix='+str(BASE/'icu-host-install'),*common],host,'icu-host-configure')
    run(['make','-j'+str(jobs)],host,'icu-host-build')
    includes=SYSROOT/'include/c++/14.2.0'
    flags=sdk_flags()+['-DU_HAVE_MMAP=0']
    env=os.environ.copy()
    env.update(CC=arch.tool('gcc'),CXX=arch.tool('g++'),AR=arch.tool('ar'),RANLIB=arch.tool('ranlib'),icu_cv_host_frag='mh-sos2',
        CFLAGS=shlex.join(flags),CXXFLAGS=shlex.join(flags+['-I'+str(includes),'-I'+str(includes/arch.TRIPLE)]),
        LDFLAGS='-nostartfiles -Wl,-T,'+str(arch.LINKER_SCRIPT)+' -L'+str(SYSROOT/'lib')+' -L'+str(BASE/'sdk')+
                (' -Wl,'+','.join(arch.LINK) if arch.LINK else ''),
        LIBS=' '.join(['-Wl,--whole-archive','-lsos2','-Wl,--no-whole-archive',*link_libraries(True)]))
    options=[str(source/'configure'),'--build='+host_triple(),'--host='+arch.TRIPLE,
        '--prefix='+str(SYSROOT),'--with-cross-build='+str(host),'--with-data-packaging=static','--disable-tools',*common]
    # ICU's C++ instantiates libstdc++'s inline code (std::call_once), which
    # follows libstdc++'s configuration; its make doesn't track those headers.
    signature=hashlib.sha256(json.dumps([options,flags,arch.prefix(),env['LDFLAGS'],'mh-sos2',digest(ROOT/'sdk/include/sos2/abi.h'),
        digest(includes/arch.TRIPLE/'bits/c++config.h')]).encode()).hexdigest();stamp=build/'.sos2-config'
    if not stamp.exists() or stamp.read_text().strip()!=signature:
        if build.exists():shutil.rmtree(build)
        run(options,build,'icu-configure',env);stamp.write_text(signature+'\n')
    run(['make','-j'+str(jobs)],build,'icu-build',env)
    with preserve_headers():run(['make','install'],build,'icu-install',env)
    trim_icu_data()
    print('Native ICU:',SYSROOT/'lib/libicuuc.a',flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command',choices=('fetch','sdk-fetch','c-sdk','newlib','sdk','unwind','libstdcxx','icu'))
    parser.add_argument('-j','--jobs',type=int,default=8)
    args=parser.parse_args()
    if args.jobs<1: parser.error('jobs must be positive')
    try:
        if args.command=='fetch': sources(fetch=True)
        elif args.command=='sdk-fetch':
            names = ['newlib'] if arch.ARCH == 'arm32' else ['newlib', 'gcc']
            sources(*names, fetch=True)
        elif args.command=='c-sdk': prepare_c_sdk(args.jobs)
        elif args.command=='newlib': newlib(args.jobs)
        elif args.command=='sdk': sdk()
        elif args.command=='unwind': unwind()
        elif args.command=='libstdcxx': libstdcxx(args.jobs)
        elif args.command=='icu': icu(args.jobs)
    except (OSError,RuntimeError,subprocess.CalledProcessError) as error: parser.exit(1,str(error)+'\n')


if __name__=='__main__': main()
