"""Fetch the engine's sources or build it, as make fetch, sdk-fetch, sdk and engine do."""
import argparse
import base64
import os
import re
import subprocess

import engine
from engine import bundle, fonts, gles, icu, libraries, sdk, shell, sources, update, webkit
from engine.arch import ARCH, COMPACT, OUT
from engine.steps import locked
from tools.host import ROOT, digest

# Mozilla's root certificates (third_party/ca-certificates/UPSTREAM.md).
ROOTS = '427c064216761a1e72a8b30f0d954d08cb6e4435a82091fb865afd20c8497285'


def root_certificates():
    """The DER certificates back to back, each a SEQUENCE with a two-byte length: every page and Update
    parse them at start, and PEM's base64 cost the phones tens of milliseconds a page."""
    path = ROOT/'third_party/ca-certificates/mozilla.pem'
    if digest(path) != ROOTS:
        raise RuntimeError(f'{path} is not the pinned file')
    return b''.join(base64.b64decode(text) for text in
                    re.findall(r'-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----', path.read_text(), re.S))


def build():
    """Everything, down to the bundle."""
    # Taken first: a file edited while the engine compiles may be in none of it.
    signature = bundle.signature()
    sdk.build()
    sdk.libstdcxx()
    icu.build()
    libraries.build()
    files = {'/lib/gles': gles.build(), '/bin/browser': webkit.build(), '/certs/roots.der': root_certificates(),
             **fonts.build(), **update.build(), **shell.build()}
    # The compact build saves about 88 KiB without Web Audio's impulse
    # responses. Its HRTF panner is silent (AudioFileReaderSOS2.cpp).
    if not COMPACT:
        files['/audio/Composite.wav'] = \
            sources.tree('webkit')/'Source/WebCore/platform/audio/resources/Composite.wav'
    bundle.write(OUT/'system.bundle', files, signature)


def main():
    parser = argparse.ArgumentParser(prog='python3 -m engine', description=engine.__doc__)
    parser.add_argument('command', choices=('fetch', 'sdk-fetch', 'sdk', 'build'))
    command = parser.parse_args().command
    # The upstreams' makefiles have an ARCH of their own.
    for variable in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES'):
        os.environ.pop(variable, None)
    try:
        if command == 'fetch':
            sources.fetch()
        elif command == 'sdk-fetch':
            sources.fetch('newlib', *([] if ARCH == 'arm32' else ['gcc']))
        else:
            with locked(OUT/'.lock'):
                sdk.build() if command == 'sdk' else build()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


main()
