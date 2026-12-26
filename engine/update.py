"""Update (programs/update), which installs releases."""
import json

from engine import sdk, sources
from engine.arch import ARCH
from tools.host import ROOT, write_if_changed
from tools.targets import PAGES, TARGETS


def devices():
    """Update's table of this architecture's boards, with their releases' addresses, and QEMU."""
    rows = [(target.board, target.update_file and f'{PAGES}{target.name}/{target.update_file}', target.noun,
             target.wifi) for target in TARGETS.values() if target.arch == ARCH]
    rows.append(('qemu', None, 'emulator', False))
    return 'static const struct device devices[] = {\n' + ''.join(
        f"    {{{json.dumps(board)}, {json.dumps(url) if url else 0}, {json.dumps(noun)}, {int(wifi)}}},\n"
        for board, url, noun, wifi in rows) + '};\n'


def build():
    """Build Update and return its file."""
    build = sources.build('update')
    write_if_changed(build/'update_targets.h', devices())
    return {'/bin/update': sdk.program('update', [ROOT/'programs/update/update.c', ROOT/'programs/http/tls.c'],
                                       ['mbedtls', 'mbedx509', 'mbedcrypto', 'graphics'], folders=(build,))}
