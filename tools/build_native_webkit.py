#!/usr/bin/env python3
"""Build the real WebKit engine against the native SOS2 SDK, for the browser."""
import argparse
import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
from pathlib import Path
import arch
from build_native_runtime import ROOT, SYSROOT
from host_tools import find_tool
import build_native_gles as gles
import build_native_mesa as mesa
from native_sources import apply_patch, copy_if_changed, digest, download, run_logged, source_tree

BASE=ROOT/('build/native-webkit'+arch.SUFFIX)
RECORD=json.loads((ROOT/'tools/browser/native-webkit.lock.json').read_text())
SOURCE=BASE/'src'/('wpewebkit-'+RECORD['version'])
ARCHIVE=ROOT/'build/native-webkit/downloads'/RECORD['url'].rsplit('/',1)[1]
PATCHES=ROOT/'tools/browser/patches'


def fetch():
    download(RECORD['url'],ARCHIVE,RECORD['sha256'])


def prepare():
    suffixes=ROOT/'third_party/publicsuffix'
    manifest=json.loads((suffixes/'manifest.json').read_text())
    for filename,key in (('public_suffix_list.dat','source_sha256'),('rules.inc','rules_sha256')):
        if digest(suffixes/filename)!=manifest[key]:raise RuntimeError('Public Suffix List checksum mismatch: '+filename)
    source_tree(ARCHIVE,SOURCE,RECORD['sha256'])
    # The port's patches touch separate files, so their order does not matter.
    patches=sorted(PATCHES.glob('wpe-'+RECORD['version']+'-*.patch'))
    if not patches:raise RuntimeError('No WebKit patches for '+RECORD['version']+' in '+str(PATCHES))
    names={patch.stem.removeprefix('wpe-'+RECORD['version']+'-'):patch for patch in patches}
    # A patch removed or renamed since it was applied stays in the tree.
    for marker in sorted(SOURCE.glob('.sos2-*-port')):
        name=marker.name.removeprefix('.sos2-').removesuffix('-port')
        if name not in names:
            raise RuntimeError('WebKit '+name+' patch is gone but still applied in '+str(SOURCE)+': revert it '
                               '(patch -R with the old patch from git) and delete '+str(marker)+', or remove the tree')
    for name,patch in names.items():
        apply_patch(SOURCE,patch,'.sos2-'+name+'-port','WebKit '+name)
    overlay=ROOT/'tools/browser/native-port'
    for path in overlay.rglob('*'):
        if not path.is_file():continue
        target=SOURCE/path.relative_to(overlay);target.parent.mkdir(parents=True,exist_ok=True)
        copy_if_changed(path,target)
    print('Native WebKit source:',SOURCE,flush=True)


def run(command,label):
    env=os.environ.copy();env['PKG_CONFIG_LIBDIR']=str(SYSROOT/'lib/pkgconfig');env['PKG_CONFIG_PATH']=''
    env['PKG_CONFIG_SYSROOT_DIR']=str(SYSROOT)
    run_logged(command,BASE/(label+'.log'),'Native WebKit',env=env)


def configure():
    prepare()
    # The 64-bit systems compile JavaScriptCore's baseline and DFG tiers;
    # sos2.jsc= picks them at run time (programs/browser/web_main.cpp).
    # WebAssembly runs there in its in-place interpreter: its BBQ and OMG
    # compilers need FTL's B3 backend, which stays out. ARM32 runs the LLInt
    # alone: WebKit 2.54 has no ARMv7 JIT, and no WebAssembly for ARMv7 or the
    # C loop. x86 has neither JIT nor an LLInt backend (offlineasm's are
    # x86-64's and ARM's): its interpreter is the LLInt compiled from C++, the
    # C loop.
    # -O2 rather than Release's -O3: smaller code, so that the system fits
    # each device's boot partition (the Nexus 5's 22 MiB, docs/nexus5.md).
    jit='ON' if arch.ARM64 or arch.X64 else 'OFF'
    options={
        'PORT':'SOS2','CMAKE_BUILD_TYPE':'Release','CMAKE_C_FLAGS_RELEASE':'-O2 -DNDEBUG',
        'CMAKE_CXX_FLAGS_RELEASE':'-O2 -DNDEBUG','ENABLE_JIT':jit,'ENABLE_DFG_JIT':jit,
        'ENABLE_FTL_JIT':'OFF','ENABLE_C_LOOP':'ON' if arch.X86 else 'OFF','ENABLE_WEBASSEMBLY':jit,
        'ENABLE_SAMPLING_PROFILER':'OFF',
        'USE_SYSTEM_MALLOC':'OFF','USE_MIMALLOC':'ON','USE_ISO_MALLOC':'OFF','USE_CAPSTONE':'OFF',
        'ENABLE_STATIC_JSC':'ON','ENABLE_REMOTE_INSPECTOR':'OFF','ENABLE_TEST_SUPPORT':'OFF',
        'EVENT_LOOP_TYPE':'generic','USE_LIBBACKTRACE':'OFF','USE_GLIB':'OFF','ENABLE_JSC_GLIB_API':'OFF',
    }
    # Touch events: pages hear the finger as a phone's browser tells them
    # (programs/browser/web_input.cpp), which the mobile user agents promise.
    # WebGL draws with ANGLE on Mesa: freedreno on the phones' Adrenos,
    # softpipe elsewhere (platform/graphics/sos2/GraphicsContextGLSOS2.cpp in
    # the port). Variable fonts: CSS's axes and @font-face's ranges; FreeType
    # reads WOFF2 itself, hence no libwoff2 (OptionsSOS2.cmake). Web Audio
    # plays through SYS_AUDIO and decodes with FFmpeg (platform/audio/sos2);
    # Web Crypto computes with Mbed TLS (crypto/sos2); WebCodecs decodes with
    # FFmpeg (platform/graphics/sos2); gamepads come from the kernel's USB
    # HID (SYS_GAMEPAD_READ, platform/gamepad/sos2), without rumble. AVIF
    # images decode with libavif and dav1d, except on ARM32
    # (tools/build_native_render.py). Media Session, notifications,
    # OffscreenCanvas, color-scheme, autocapitalize and the tap highlight
    # colour are WPE's, with the browser's own notification banner.
    options.update(USE_SKIA='ON',USE_SKIA_OPENTYPE_SVG='OFF',ENABLE_VIDEO='ON',ENABLE_MEDIA_SOURCE='ON',ENABLE_WEB_AUDIO='ON',
        ENABLE_TOUCH_EVENTS='ON',ENABLE_VARIATION_FONTS='ON',
        ENABLE_WEB_RTC='OFF',ENABLE_MEDIA_STREAM='OFF',ENABLE_SPEECH_SYNTHESIS='OFF',ENABLE_SPELLCHECK='OFF',
        ENABLE_XSLT='OFF',ENABLE_GAMEPAD='ON',ENABLE_WEBGL='ON',ENABLE_WEBGPU='OFF',ENABLE_GPU_PROCESS='OFF',
        ENABLE_ASYNC_SCROLLING='OFF',ENABLE_OFFSCREEN_CANVAS='ON',ENABLE_OFFSCREEN_CANVAS_IN_WORKERS='ON',
        ENABLE_WEB_CODECS='ON',ENABLE_NOTIFICATIONS='ON',ENABLE_MEDIA_SESSION='ON',
        ENABLE_DARK_MODE_CSS='ON',ENABLE_AUTOCAPITALIZE='ON',ENABLE_CSS_TAP_HIGHLIGHT_COLOR='ON',
        ENABLE_PERIODIC_MEMORY_MONITOR='OFF',ENABLE_RESOURCE_USAGE='OFF',
        USE_LIBHYPHEN='OFF',USE_AVIF='OFF' if arch.COMPACT else 'ON',USE_JPEGXL='OFF',USE_LCMS='OFF',USE_WOFF2='OFF')
    for variable,executable,option in (('BISON','bison','BISON_EXECUTABLE'),
            ('GPERF','gperf','GPERF_EXECUTABLE'),('RUBY','ruby','Ruby_EXECUTABLE')):
        tool=find_tool(variable,executable)
        if not tool:raise RuntimeError('Install the host build dependency: '+executable)
        options[option]=tool
    unifdef=find_tool('UNIFDEF','unifdef')
    if unifdef:options.update(USE_SYSTEM_UNIFDEF='ON',UNIFDEF_EXECUTABLE=unifdef)
    # WebGL links libgles, the GL library's stubs.
    options.update(SOS2_GLES_LIBRARY=str(gles.LIBRARY))
    signature=hashlib.sha256((json.dumps([options,arch.prefix()])+''.join(digest(p) for p in arch.CMAKE_INPUTS)).encode()).hexdigest()
    destination=BASE/'webcore-build'
    # Generated header copies outlive CMake's cache, and stale ones from
    # another WebKit version get compiled: a new version starts empty.
    version=destination/'.sos2-version'
    if destination.exists() and (not version.exists() or version.read_text().strip()!=RECORD['version']):
        shutil.rmtree(destination)
    stamp=destination/'.sos2-config';fresh=[] if stamp.exists() and stamp.read_text().strip()==signature else ['--fresh']
    run(['cmake',*fresh,'-S',str(SOURCE),'-B',str(destination),'-G','Ninja',
        '-DCMAKE_TOOLCHAIN_FILE='+str(arch.CMAKE_TOOLCHAIN),
        *['-D'+key+'='+value for key,value in options.items()]],'webcore-configure')
    stamp.write_text(signature+'\n')
    version.write_text(RECORD['version']+'\n')


def pack_web():
    from runtime_bundle import bundle
    from build_native_render import RECORDS,prepare as prepare_dependency
    from browser_fonts import resources as font_resources, subset
    fonts=prepare_dependency(next(x for x in RECORDS if x['name']=='fonts'))
    linked=BASE/'webcore-build/bin/sos2-browser.elf'
    executable=BASE/'sos2-browser.elf'
    subprocess.run([arch.tool('strip'),'--strip-unneeded','-o',str(executable),str(linked)],check=True)
    # Web documents and assets live on the private writable disk, never here.
    files={'/bin/sos2-browser':executable,'/lib/sos2-gles':gles.STRIPPED,'/fonts/LICENSE':fonts/'LICENSE'}
    roots=ROOT/'third_party/ca-certificates/mozilla.pem'
    if digest(roots)!='427c064216761a1e72a8b30f0d954d08cb6e4435a82091fb865afd20c8497285':raise RuntimeError('Unexpected Mozilla trust bundle digest')
    # Web content and runtime configuration cannot change trust anchors. The
    # roots go as their DER certificates, back to back, each a SEQUENCE with
    # a two-byte length: every page and the updater parse them at start, and
    # PEM's base64 cost the phones tens of milliseconds a page.
    der=b''.join(base64.b64decode(block) for block in
                 re.findall(rb'-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----',roots.read_bytes(),re.S))
    at=0
    while at<len(der):
        if der[at:at+2]!=b'\x30\x82':raise RuntimeError('Unexpected root certificate encoding')
        at+=4+int.from_bytes(der[at+2:at+4],'big')
    if at!=len(der) or not der:raise RuntimeError('Unexpected root certificate encoding')
    roots_der=BASE/'roots.der';roots_der.write_bytes(der)
    files['/certs/roots.der']=roots_der
    # Web Audio's HRTF impulse responses, 88 KiB compressed, which the Nexus
    # 5's boot partition has no room for: on ARM32 an HRTF panner is silent
    # (platform/audio/sos2/AudioFileReaderSOS2.cpp).
    if not arch.COMPACT:
        files['/audio/Composite.wav']=SOURCE/'Source/WebCore/platform/audio/resources/Composite.wav'
    # DejaVu's upright faces cut to English text (tools/browser_fonts.py):
    # WebKit slants them for italics (FontCacheSkia.cpp's synthetic oblique).
    for family in ('DejaVuSans','DejaVuSerif','DejaVuSansMono'):
        for style in ('','-Bold'):
            name=family+style+'.ttf';files['/fonts/'+name]=subset(fonts/'ttf'/name,'latin')
    files.update(font_resources())
    from system_programs import SOURCES_SUFFIX,files as system_files,signature
    programs=signature();files.update(system_files())
    destination=BASE/'native-web.bundle'
    bundle(destination,files)
    destination.with_name(destination.name+SOURCES_SUFFIX).write_text(programs+'\n')
    print('Native WebKit bundle:',destination,flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('command',choices=('fetch','build'))
    parser.add_argument('-j','--jobs',type=int,default=6);args=parser.parse_args()
    try:
        if args.command=='fetch':fetch()
        else:
            mesa.build(args.jobs);gles.build();configure()
            run(['cmake','--build',str(BASE/'webcore-build'),'--target','sos2-browser','-j',str(args.jobs)],'webcore-build')
            pack_web()
    except (OSError,RuntimeError) as error:parser.exit(1,str(error)+'\n')


if __name__=='__main__':main()
