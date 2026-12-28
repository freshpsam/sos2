"""WebKit, linked with the browser (programs/browser) into one program."""
import re
import subprocess

from engine import sdk, sources
from engine.arch import ARCH, COMPACT, JOBS, tool
from engine.steps import run
from tools.host import find_tool, write_if_changed

# The 64-bit systems and ARM32 compile JavaScriptCore's baseline and DFG tiers;
# sos2.jsc= picks them at run time (programs/browser). ARM32's, which WebKit
# 2.54 no longer builds and the patch restores, run only when it asks: there
# JavaScriptCore's own default is the LLInt alone. WebAssembly runs on the
# 64-bit systems in its in-place interpreter: its BBQ and OMG compilers need
# FTL's B3 backend, which stays out, and WebKit has none for ARMv7 or the C
# loop. x86 has neither JIT nor an LLInt backend (offlineasm's are x86-64's and
# ARM's): its interpreter is the LLInt compiled from C++, the C loop.
JIT = ARCH != 'x86'
WEBASSEMBLY = ARCH in ('arm64', 'x64')
# Touch events: pages hear the finger as a phone's browser tells them
# (programs/browser), which the mobile user agents promise. WebGL draws with
# ANGLE on the system's GL library (platform/graphics/sos2 in the port). Variable
# fonts: CSS's axes and @font-face's ranges; FreeType reads WOFF2 itself, hence no
# libwoff2 (OptionsSOS2.cmake). Web Audio plays through SYS_AUDIO and decodes with
# FFmpeg (platform/audio/sos2); Web Crypto computes with Mbed TLS (crypto/sos2);
# WebCodecs decodes with FFmpeg. Media Session, notifications, OffscreenCanvas,
# color-scheme, autocapitalize and the tap highlight colour are WPE's, with the
# browser's own notification banner. What is not listed keeps WebKit's default.
FEATURES = {
    'C_LOOP': ARCH == 'x86', 'JIT': JIT, 'DFG_JIT': JIT, 'WEBASSEMBLY': WEBASSEMBLY, 'STATIC_JSC': True,
    'MEDIA_SOURCE': True, 'WEB_CODECS': True, 'MEDIA_SESSION': True, 'WEBGL': True, 'TOUCH_EVENTS': True,
    'VARIATION_FONTS': True, 'OFFSCREEN_CANVAS': True, 'OFFSCREEN_CANVAS_IN_WORKERS': True, 'DARK_MODE_CSS': True,
    'AUTOCAPITALIZE': True, 'CSS_TAP_HIGHLIGHT_COLOR': True,
    'FTL_JIT': False, 'SAMPLING_PROFILER': False, 'XSLT': False}
LIBRARIES = {
    'MIMALLOC': True, 'SKIA': True, 'AVIF': not COMPACT,
    'SYSTEM_MALLOC': False, 'ISO_MALLOC': False, 'JPEGXL': False, 'LCMS': False, 'WOFF2': False}


def build():
    """Build the browser and return it."""
    options = {'PORT': 'SOS2',
               # Not Release's -O3: smaller code, so that the system fits each device's
               # boot partition (the Nexus 5's 22 MiB, docs/nexus5.md).
               'CMAKE_C_FLAGS_RELEASE': '-O2 -DNDEBUG', 'CMAKE_CXX_FLAGS_RELEASE': '-O2 -DNDEBUG'}
    for prefix, table in (('ENABLE', FEATURES), ('USE', LIBRARIES)):
        options.update({f'{prefix}_{name}': 'ON' if on else 'OFF' for name, on in table.items()})
    for name, option in (('bison', 'BISON_EXECUTABLE'), ('gperf', 'GPERF_EXECUTABLE'), ('ruby', 'Ruby_EXECUTABLE')):
        options[option] = find_tool(name)
        if not options[option]:
            raise RuntimeError(f'Install the host build dependency: {name}')
    if unifdef := find_tool('unifdef'):
        options.update(USE_SYSTEM_UNIFDEF='ON', UNIFDEF_EXECUTABLE=unifdef)
    build, source = sources.build('webkit'), sources.tree('webkit')
    # The browser's clients derive from WebCore's empty ones, whose answers are all final.
    for name in ('EmptyClients.h', 'EmptyFrameLoaderClient.h'):
        header = source/'Source/WebCore/loader'/name
        write_if_changed(header, re.sub(r'\bfinal\b', 'override', header.read_text()))
    sdk.cmake(build, source, options, 'webkit-configure')
    run(['cmake', '--build', build, '--target', 'sos2-browser', '-j', JOBS], 'webkit')
    browser = build/'bin/browser'
    subprocess.run([tool('strip'), '--strip-unneeded', '-o', browser, build/'bin/sos2-browser.elf'], check=True)
    return browser
