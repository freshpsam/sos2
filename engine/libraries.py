"""The libraries below WebKit, Update and Shell: compression, images, fonts, XML, SQLite,
TLS, HTTP/2 and media."""
from engine import sdk, sources
from engine.arch import ARCH, COMPACT, CPU, JOBS, LIB, PROCESSOR, SYSROOT, tool
from engine.steps import configure, install, run
from tools.host import copy_if_changed

# FFmpeg serves the media player (platform/graphics/sos2 in WebKit's port),
# which parses MSE's MP4 itself: H.264 and AAC with their NEON code, swscale for
# frames and swresample for sound. Media files outside MSE, and Web Audio's
# decodeAudioData, read their containers with libavformat, from memory or the
# page's network loads (no protocols): MP4, MP3, WAV, Ogg, FLAC, WebM and ADTS,
# with the codecs they carry. WebCodecs decodes with the same decoders. VP8 and
# VP9 take 0.36 MiB compressed; the port asks FFmpeg which decoders it has.
VP = [] if COMPACT else ['vp8', 'vp9']
FFMPEG = {
    'decoder': ['h264', *VP, 'aac', 'mp3float', 'vorbis', 'opus', 'flac', 'pcm_u8', 'pcm_s16le', 'pcm_s16be',
                'pcm_s24le', 'pcm_s32le', 'pcm_f32le', 'pcm_f64le', 'pcm_alaw', 'pcm_mulaw'],
    'demuxer': ['mov', 'mp3', 'wav', 'ogg', 'flac', 'matroska', 'aac'],
    'parser': ['aac', 'h264', *VP, 'mpegaudio', 'vorbis', 'opus', 'flac']}

# Built with CMake, with these options, in an order that each finds what it needs.
CMAKE = {
    'png': dict(PNG_SHARED='OFF', PNG_TESTS='OFF', PNG_TOOLS='OFF', PNG_ARM_NEON='off'),
    'jpeg': dict(ENABLE_SHARED='OFF', WITH_SIMD='OFF', WITH_TURBOJPEG='OFF'),
    # FreeType unpacks WOFF2 web fonts with brotli's decoder
    # (WOFFFileFormatSOS2.cpp), which br responses use too (programs/http).
    'brotli': dict(BROTLI_BUILD_TOOLS='OFF', BROTLI_DISABLE_TESTS='ON'),
    'freetype': dict(FT_DISABLE_BZIP2='ON', FT_REQUIRE_BROTLI='ON', FT_DISABLE_HARFBUZZ='ON'),
    'harfbuzz': dict(HB_HAVE_ICU='ON', HB_HAVE_FREETYPE='ON', HB_HAVE_GLIB='OFF', HB_HAVE_GOBJECT='OFF',
                     HB_BUILD_UTILS='OFF', HB_BUILD_SUBSET='OFF'),
    'webp': dict(WEBP_BUILD_ANIM_UTILS='OFF', WEBP_BUILD_CWEBP='OFF', WEBP_BUILD_DWEBP='OFF', WEBP_BUILD_GIF2WEBP='OFF',
                 WEBP_BUILD_IMG2WEBP='OFF', WEBP_BUILD_VWEBP='OFF', WEBP_BUILD_WEBPINFO='OFF', WEBP_BUILD_WEBPMUX='OFF',
                 WEBP_BUILD_EXTRAS='OFF', WEBP_USE_THREAD='OFF'),
    'libxml2': dict(LIBXML2_WITH_ICONV='OFF', LIBXML2_WITH_LZMA='OFF', LIBXML2_WITH_PYTHON='OFF',
                    LIBXML2_WITH_TESTS='OFF', LIBXML2_WITH_PROGRAMS='OFF', LIBXML2_WITH_HTTP='OFF',
                    LIBXML2_WITH_FTP='OFF'),
    'mbedtls': dict(ENABLE_PROGRAMS='OFF', ENABLE_TESTING='OFF'),
    'nghttp2': dict(ENABLE_LIB_ONLY='ON', BUILD_STATIC_LIBS='ON', ENABLE_DOC='OFF', BUILD_TESTING='OFF',
                    ENABLE_HTTP3='OFF'),
    # Decoding alone, with dav1d; its own YUV conversion and scaling.
    'avif': dict(AVIF_CODEC_DAV1D='SYSTEM', AVIF_LIBYUV='OFF', AVIF_LIBSHARPYUV='OFF', AVIF_LIBXML2='OFF',
                 AVIF_ZLIBPNG='OFF', AVIF_JPEG='OFF', AVIF_BUILD_APPS='OFF', AVIF_BUILD_TESTS='OFF')}


def cmake(name):
    build = sources.build(name)
    sdk.cmake(build, sources.tree(name), dict(CMAKE_INSTALL_PREFIX=SYSROOT, CMAKE_INSTALL_LIBDIR='lib',
                                              BUILD_SHARED_LIBS='OFF') | CMAKE[name], f'{name}-configure')
    run(['cmake', '--build', build, '-j', JOBS], name)
    install(['cmake', '--install', build], f'{name}-install')


def zlib():
    source = sources.tree('zlib')
    sdk.library('z', [source/f'{name}.c' for name in (
        'adler32 compress crc32 deflate gzclose gzlib gzread gzwrite infback inffast inflate inftrees trees uncompr '
        'zutil').split()], '-DHAVE_UNISTD_H')
    for header in ('zlib.h', 'zconf.h'):
        copy_if_changed(source/header, SYSROOT/'include'/header)


def sqlite():
    source = sources.tree('sqlite')
    sdk.library('sqlite3', [source/'sqlite3.c', sdk.SDK/'sqlite/vfs.c'], f'-I{source}', *(
        f'-DSQLITE_{setting}' for setting in (
            'OS_OTHER=1', 'THREADSAFE=1', 'MUTEX_PTHREADS=1', 'OMIT_LOAD_EXTENSION=1', 'MAX_MMAP_SIZE=0',
            'TEMP_STORE=3', 'DEFAULT_MEMSTATUS=0')))
    for header in ('sqlite3.h', 'sqlite3ext.h'):
        copy_if_changed(source/header, SYSROOT/'include'/header)


def ffmpeg():
    build = sources.build('ffmpeg')
    # x64's and x86's assembly (NASM) picks its SIMD at run time: CPUID shows
    # no AVX while the kernel leaves its state off (arch/x64/cpu.c). x64's is
    # position-independent, as programs are linked above 4 GiB. The ARM
    # processors have NEON and nothing later (no SVE, dot product or I8MM).
    simd = {'arm32': ['--disable-runtime-cpudetect', '--enable-neon'],
            'arm64': ['--disable-runtime-cpudetect', '--disable-dotprod', '--disable-i8mm', '--disable-sve',
                      '--disable-sve2'],
            'x64': ['--enable-pic'], 'x86': []}[ARCH]
    configure(build, [
        sources.tree('ffmpeg')/'configure', f'--prefix={SYSROOT}', '--enable-cross-compile', '--target-os=none',
        f'--arch={PROCESSOR}', *(f"--{option}={tool(program)}" for option, program in (
            ('cc', 'gcc'), ('ar', 'ar'), ('ranlib', 'ranlib'), ('nm', 'nm'), ('strip', 'strip'))),
        f"--extra-cflags={' '.join(sdk.flags())}",
        # Its tests link with the CPU's flags too, which pick ARM32's hard-float libgcc.
        f"--extra-ldflags={' '.join([*CPU, *sdk.link_flags()])}", f"--extra-libs={' '.join(sdk.link_libraries())}",
        '--enable-static', '--disable-shared', '--disable-debug', '--disable-everything', '--disable-programs',
        '--disable-doc', '--disable-network', '--disable-autodetect', '--disable-avdevice', '--disable-avfilter',
        *(f"--enable-{kind}={','.join(names)}" for kind, names in FFMPEG.items()), '--enable-pthreads', *simd],
        'ffmpeg-configure')
    run(['make', f'-j{JOBS}'], 'ffmpeg', build)
    install(['make', 'install'], 'ffmpeg-install', build)


def dav1d():
    """AV1 pictures with 8, 10 and 12 bits, for AVIF. Its assembly picks the SIMD at run time, as
    FFmpeg's does."""
    build = sources.build('dav1d')
    meson = sdk.meson(build, sources.tree('dav1d'), [
        '--buildtype=release', '-Doptimization=2', '-Db_ndebug=true', '-Ddefault_library=static',
        '-Db_staticpic=false', f'--prefix={SYSROOT}', '--libdir=lib', '-Denable_tools=false', '-Denable_tests=false',
        '-Denable_examples=false', '-Dlogging=false', '-Dxxhash_muxer=disabled'])
    run(['ninja', '-C', build, '-j', JOBS], 'dav1d')
    install([meson, 'install', '-C', build, '--no-rebuild'], 'dav1d-install')


def build():
    zlib()
    sqlite()
    ffmpeg()
    # libpng's own name for its library, on a system unknown to CMake; FindPNG
    # looks for the usual one.
    alias = LIB/'libpng.a'
    if not alias.is_symlink():
        alias.symlink_to('liblibpng16_static.a')
    if not COMPACT:
        dav1d()
    for name in CMAKE:
        if name != 'avif' or not COMPACT:
            cmake(name)
