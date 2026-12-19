#!/usr/bin/env python3
"""Source-build WebCore's portable dependencies for the native SOS2 ABI."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import zipfile
import arch
from build_native_runtime import ROOT,SYSROOT,link_flags,link_libraries,meson_cross,meson_setup,sdk_flags,preserve_headers
from native_sources import apply_patch,copy_if_changed,digest,download,install_source,run_logged,write_if_changed

BASE=ROOT/('build/native-webkit'+arch.SUFFIX)
# Pinned archives are the same for every architecture: one folder holds them.
DOWNLOADS=ROOT/'build/native-webkit/downloads'
RECORDS=json.loads((ROOT/'tools/browser/native-render.lock.json').read_text())['sources']


def fetch():
    for record in RECORDS:download(record['url'],DOWNLOADS/record['archive'],record['sha256'])


def prepare(record):
    archive=DOWNLOADS/record['archive']
    directory=record['archive'].removesuffix('.tar.bz2') if record['name']=='mbedtls' else record['name']
    destination=BASE/'dependencies/src'/directory
    stamp=destination/'.sos2-source'
    if destination.exists():
        if stamp.is_file() and stamp.read_text().strip()==record['sha256']:return destination
        raise RuntimeError('Unrecognized source directory: '+str(destination))
    if not archive.exists() or digest(archive)!=record['sha256']:raise RuntimeError('Fetch pinned source: '+record['name'])
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.' + directory + '-', dir=destination.parent) as staging:
        temporary = Path(staging)
        if zipfile.is_zipfile(archive):
            with zipfile.ZipFile(archive) as source:
                for member in source.namelist():
                    if Path(member).is_absolute() or '..' in Path(member).parts:raise RuntimeError('Unsafe archive path')
                source.extractall(temporary)
        else:
            with tarfile.open(archive) as source:source.extractall(temporary,filter='data')
        children=list(temporary.iterdir())
        if len(children)!=1 or not children[0].is_dir():raise RuntimeError('Expected one source directory')
        install_source(children[0], destination, record['sha256'])
    return destination


def run(command,label,cwd=None):
    # Without make engine's command line, whose ARCH=arm32 or arm64 would
    # override FFmpeg's own ARCH and leave out its assembly.
    env={name:value for name,value in os.environ.items() if name not in ('MAKEFLAGS','MFLAGS','MAKEOVERRIDES')}
    env['PKG_CONFIG_LIBDIR']=str(SYSROOT/'lib/pkgconfig');env['PKG_CONFIG_PATH']='';env['PKG_CONFIG_SYSROOT_DIR']=str(SYSROOT)
    run_logged(command,BASE/'dependencies'/(label+'.log'),'Native dependency',cwd,env)


def static_library(name,sources,includes=(),definitions=()):
    build=BASE/'dependencies'/name;build.mkdir(parents=True,exist_ok=True);objects=[]
    for source in sources:
        output=build/(source.name+'.o');objects.append(str(output))
        run([arch.tool('gcc'),*sdk_flags(),*['-I'+str(x) for x in includes],*['-D'+x for x in definitions],
             '-c',str(source),'-o',str(output)],name+'-'+source.name)
    archive=SYSROOT/'lib'/('lib'+name+'.a');archive.unlink(missing_ok=True)
    run([arch.tool('ar'),'rcs',str(archive),*objects],name+'-archive')


def patch_xml_encoding(source):
    # ARM EABI uses small enums. libxml2 2.14's new enum-returning converters
    # still returned byte counts, truncating successful output >=128 bytes.
    # Keep the native ABI; return status codes and preserve legacy int counts.
    apply_patch(source,ROOT/'tools/browser/patches/libxml2-2.14.4-sos2-encoding.patch','.sos2-encoding-patch','XML encoding')


def build(record,jobs):
    name=record['name']
    # AVIF images, dav1d's AV1 decoder through libavif, stay out of compact
    # builds (arch.COMPACT).
    if name in ('dav1d','avif') and arch.COMPACT:return
    source=prepare(record)
    output=BASE/'dependencies'/((source.name if name=='mbedtls' else name)+'-build')
    if name=='xml2' and arch.SHORT_ENUMS:patch_xml_encoding(source)
    if name=='fonts':return
    if name=='zlib':
        files='adler32 compress crc32 deflate gzclose gzlib gzread gzwrite infback inffast inflate inftrees trees uncompr zutil'.split()
        static_library('z',[source/(x+'.c') for x in files],[source],['HAVE_UNISTD_H'])
        for header in ('zlib.h','zconf.h'):copy_if_changed(source/header,SYSROOT/'include'/header)
        return
    if name=='sqlite':
        amalgamation=source/'sqlite3.c';text=amalgamation.read_text()
        old='#  if SQLITE_OS_UNIX\n#    define SQLITE_MUTEX_PTHREADS'
        new='#  if SQLITE_OS_UNIX || defined(SQLITE_MUTEX_PTHREADS)\n#    define SQLITE_MUTEX_PTHREADS'
        if text.count(old)==1:amalgamation.write_text(text.replace(old,new))
        elif text.count(new)!=1:raise RuntimeError('Unrecognized SQLite mutex selection')
        static_library('sqlite3',[source/'sqlite3.c',ROOT/'sdk/runtime/sqlite_vfs.c'],[source],
            ['SQLITE_OS_OTHER=1','SQLITE_THREADSAFE=1','SQLITE_MUTEX_PTHREADS=1','SQLITE_OMIT_LOAD_EXTENSION=1',
             'SQLITE_MAX_MMAP_SIZE=0','SQLITE_TEMP_STORE=3','SQLITE_DEFAULT_MEMSTATUS=0'])
        for header in ('sqlite3.h','sqlite3ext.h'):copy_if_changed(source/header,SYSROOT/'include'/header)
        return
    if name=='ffmpeg':
        ffmpeg(source,output,jobs)
        return
    if name=='dav1d':
        dav1d(source,output,jobs)
        return
    options={
        'png':{'PNG_SHARED':'OFF','PNG_STATIC':'ON','PNG_TESTS':'OFF','PNG_TOOLS':'OFF','PNG_ARM_NEON':'off'},
        'jpeg':{'ENABLE_SHARED':'OFF','ENABLE_STATIC':'ON','WITH_SIMD':'OFF','WITH_TURBOJPEG':'OFF'},
        # FreeType unpacks WOFF2 web fonts with brotli's decoder
        # (WOFFFileFormatSOS2.cpp), which the browser's br responses use too
        # (http_client.cpp).
        'brotli':{'BROTLI_BUILD_TOOLS':'OFF','BROTLI_DISABLE_TESTS':'ON'},
        'freetype':{'FT_DISABLE_BZIP2':'ON','FT_REQUIRE_BROTLI':'ON','FT_DISABLE_HARFBUZZ':'ON'},
        'harfbuzz':{'HB_HAVE_ICU':'ON','HB_HAVE_FREETYPE':'ON','HB_HAVE_GLIB':'OFF','HB_HAVE_GOBJECT':'OFF','HB_BUILD_UTILS':'OFF','HB_BUILD_SUBSET':'OFF'},
        'webp':{'WEBP_BUILD_ANIM_UTILS':'OFF','WEBP_BUILD_CWEBP':'OFF','WEBP_BUILD_DWEBP':'OFF','WEBP_BUILD_GIF2WEBP':'OFF','WEBP_BUILD_IMG2WEBP':'OFF','WEBP_BUILD_VWEBP':'OFF','WEBP_BUILD_WEBPINFO':'OFF','WEBP_BUILD_WEBPMUX':'OFF','WEBP_BUILD_EXTRAS':'OFF','WEBP_USE_THREAD':'OFF'},
        'xml2':{'LIBXML2_WITH_ICONV':'OFF','LIBXML2_WITH_LZMA':'OFF','LIBXML2_WITH_PYTHON':'OFF','LIBXML2_WITH_TESTS':'OFF','LIBXML2_WITH_PROGRAMS':'OFF','LIBXML2_WITH_HTTP':'OFF','LIBXML2_WITH_FTP':'OFF','CMAKE_HAVE_LIBC_PTHREAD':'1'},
        'mbedtls':{'ENABLE_PROGRAMS':'OFF','ENABLE_TESTING':'OFF','USE_SHARED_MBEDTLS_LIBRARY':'OFF','USE_STATIC_MBEDTLS_LIBRARY':'ON',
                   'MBEDTLS_CONFIG_FILE':str(ROOT/'tools/browser/mbedtls-sos2.h')},
        'nghttp2':{'ENABLE_LIB_ONLY':'ON','BUILD_STATIC_LIBS':'ON',
                   'ENABLE_DOC':'OFF','BUILD_TESTING':'OFF','ENABLE_HTTP3':'OFF'},
        # Decoding alone, with dav1d; its own YUV conversion and scaling.
        'avif':{'AVIF_CODEC_DAV1D':'SYSTEM','AVIF_LIBYUV':'OFF','AVIF_LIBSHARPYUV':'OFF','AVIF_LIBXML2':'OFF',
                'AVIF_ZLIBPNG':'OFF','AVIF_JPEG':'OFF','AVIF_BUILD_APPS':'OFF','AVIF_BUILD_TESTS':'OFF'},
    }[name]
    configure=['-S',str(source),'-B',str(output),'-G','Ninja',
         '-DCMAKE_TOOLCHAIN_FILE='+str(arch.CMAKE_TOOLCHAIN),'-DCMAKE_BUILD_TYPE=Release',
         '-DCMAKE_INSTALL_PREFIX='+str(SYSROOT),'-DCMAKE_INSTALL_LIBDIR=lib','-DBUILD_SHARED_LIBS=OFF',
         *['-D'+key+'='+value for key,value in options.items()]]
    # CMake keeps the first configure's toolchain flags in its cache. Start
    # fresh whenever these options, the compiler prefix or the SDK toolchain
    # file change.
    signature=hashlib.sha256((json.dumps([configure,arch.prefix()])+''.join(digest(p) for p in arch.CMAKE_INPUTS)).encode()).hexdigest()
    stamp=output/'.sos2-config'
    fresh=[] if stamp.exists() and stamp.read_text().strip()==signature else ['--fresh']
    run(['cmake',*fresh,*configure],name+'-configure')
    stamp.write_text(signature+'\n')
    run(['cmake','--build',str(output),'-j',str(jobs)],name+'-build')
    with preserve_headers():run(['cmake','--install',str(output)],name+'-install')
    if name=='png':
        # libpng's Generic CMake target uses this non-Unix archive basename.
        # Supply the conventional name used by FreeType/WebKit's FindPNG.
        library=SYSROOT/'lib/liblibpng16_static.a';alias=SYSROOT/'lib/libpng.a'
        if not library.is_file():raise RuntimeError('Missing native PNG archive')
        if alias.exists() or alias.is_symlink():
            if alias.resolve()!=library.resolve():raise RuntimeError('Unexpected PNG library alias: '+str(alias))
        else:alias.symlink_to(library.name)
    if name=='mbedtls':
        (SYSROOT/'include/sos2').mkdir(exist_ok=True)
        copy_if_changed(ROOT/'tools/browser/mbedtls-sos2.h',SYSROOT/'include/sos2/mbedtls_config.h')


def ffmpeg(source,output,jobs):
    # For the engine's media player (platform/graphics/sos2 in the WebCore
    # port), which parses MSE's MP4 itself: H.264 and AAC with their NEON
    # code, swscale for frames and swresample for SYS_AUDIO_WRITE. Media files
    # outside MSE and Web Audio's decodeAudioData read their containers with
    # libavformat, from memory or the page's network loads (no protocols):
    # MP4, MP3, WAV, Ogg, FLAC, WebM and ADTS, with the codecs they carry.
    # WebCodecs decodes with the same decoders. VP8 and VP9, 0.36 MiB
    # compressed, stay out of ARM32's, for the phones' boot partitions: the
    # port asks FFmpeg which decoders it has.
    vp=[] if arch.COMPACT else ['vp8','vp9']
    configure=[str(source/'configure'),'--prefix='+str(SYSROOT),'--enable-cross-compile','--target-os=none',
        '--arch='+arch.MESON_CPU[0],
        '--cc='+arch.tool('gcc'),'--ar='+arch.tool('ar'),
        '--ranlib='+arch.tool('ranlib'),'--nm='+arch.tool('nm'),'--strip='+arch.tool('strip'),
        '--extra-cflags='+' '.join([*sdk_flags(),'-I'+str(output/'include')]),
        # Link tests need the CPU flags too: they pick ARM32's hard-float libgcc.
        '--extra-ldflags='+' '.join([*arch.CPU,*link_flags()]),
        '--extra-libs='+' '.join(link_libraries()),'--enable-static','--disable-shared','--disable-debug',
        '--disable-everything','--disable-programs','--disable-doc','--disable-network','--disable-autodetect',
        '--enable-avformat','--disable-avdevice','--disable-avfilter','--enable-swscale','--enable-swresample',
        '--enable-decoder='+','.join(['h264',*vp,'aac','mp3float','vorbis','opus','flac','pcm_u8','pcm_s16le',
            'pcm_s16be','pcm_s24le','pcm_s32le','pcm_f32le','pcm_f64le','pcm_alaw','pcm_mulaw']),
        '--enable-demuxer=mov,mp3,wav,ogg,flac,matroska,aac',
        '--enable-parser='+','.join(['aac','h264',*vp,'mpegaudio','vorbis','opus','flac']),'--enable-pthreads',
        # The Cortex-A53 has NEON and nothing later (no SVE, dot product or I8MM).
        # x64's and x86's assembly (NASM) picks its SIMD at run time: CPUID
        # shows no AVX while the kernel leaves its state off (arch/x64/cpu.c);
        # x64's is position-independent, as programs are linked above 4 GiB.
        *(['--disable-runtime-cpudetect','--disable-dotprod','--disable-i8mm','--disable-sve','--disable-sve2'] if arch.ARM64
          else ['--enable-pic'] if arch.X64 else [] if arch.X86 else ['--disable-runtime-cpudetect','--enable-neon'])]
    # The SDK's -isystem sysroot puts Newlib's <stdatomic.h>, FreeBSD's
    # struct-wrapped atomics, ahead of GCC's C11 one, which FFmpeg needs.
    compiler=subprocess.run([arch.tool('gcc'),'-print-file-name=include'],check=True,capture_output=True,text=True)
    atomics=Path(compiler.stdout.strip())/'stdatomic.h'
    if not atomics.is_file():raise RuntimeError('Missing GCC <stdatomic.h>: '+str(atomics))
    signature=hashlib.sha256(json.dumps([configure,arch.prefix()]).encode()).hexdigest()
    stamp=output/'.sos2-config'
    if not stamp.exists() or stamp.read_text().strip()!=signature:
        if output.exists():shutil.rmtree(output)
        output.mkdir(parents=True,exist_ok=True)
        write_if_changed(output/'include/stdatomic.h','#include "'+str(atomics)+'"\n')
        run(configure,'ffmpeg-configure',output)
        stamp.write_text(signature+'\n')
    else:
        write_if_changed(output/'include/stdatomic.h','#include "'+str(atomics)+'"\n')
    run(['make','-j',str(jobs)],'ffmpeg-build',output)
    with preserve_headers():run(['make','install'],'ffmpeg-install',output)


def dav1d(source,output,jobs):
    # 8-bit and 10- or 12-bit pictures. Its assembly picks the SIMD at run
    # time, as FFmpeg's does.
    cross=meson_cross(BASE/'dependencies/meson',sdk_flags(),sdk_flags(),link_flags(),SYSROOT/'lib/pkgconfig')
    options=['--buildtype=release','-Doptimization=2','-Db_ndebug=true','-Ddefault_library=static','-Db_staticpic=false',
        '--prefix='+str(SYSROOT),'--libdir=lib','-Dbitdepths=8,16','-Denable_tools=false','-Denable_tests=false',
        '-Denable_examples=false','-Dlogging=false','-Dxxhash_muxer=disabled']
    meson=meson_setup(output,source,cross,options,lambda command:run(command,'dav1d-configure'))
    run(['ninja','-C',str(output),'-j',str(jobs)],'dav1d-build')
    with preserve_headers():run([meson,'install','-C',str(output),'--no-rebuild'],'dav1d-install')


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('command',choices=('fetch','build'))
    parser.add_argument('-j','--jobs',type=int,default=6)
    args=parser.parse_args()
    if args.jobs<1:parser.error('jobs must be positive')
    try:
        if args.command=='fetch':fetch()
        else:
            for record in RECORDS:build(record,args.jobs)
    except (OSError,RuntimeError,subprocess.CalledProcessError) as error:parser.exit(1,str(error)+'\n')


if __name__=='__main__':main()
