"""System programs shipped beside the browser, and the source stamp checked at packaging."""
import hashlib
from pathlib import Path
import subprocess
import arch
import build_native_shell as shell
import build_native_runtime as runtime
from targets import update_targets_header

ROOT = runtime.ROOT
SOURCES_SUFFIX = '.sources'
UPDATE = ROOT / 'programs/update'


def update_includes():
    directory = runtime.BASE/'update'
    update_targets_header(directory, arch.ARCH)
    return [directory]


def sources():
    """System programs, the browser port, the SDK and the resource bundle packer."""
    tools = ROOT/'tools'
    found = {tools/name for name in ('runtime_bundle.py', 'targets.py', 'system_programs.py',
                                     'arch.py', 'browser_fonts.py', 'font_subset.cc',
                                     'native_sources.py', 'host_tools.py',
                                     'browser/icu-sos2.mk', 'browser/mbedtls-sos2.h')}
    found.update(tools.glob('build_native_*.py'))
    found.update((tools/'browser/patches').glob('*.patch'))
    found.update((tools/'browser').glob('native-*.lock.json'))
    found.update(shell.sources())
    inputs = [ROOT/'kernel/graphics.c', *runtime.program_sources(UPDATE)]
    flags = [*runtime.sdk_flags(), *[f'-I{path}' for path in update_includes()]]
    listed = subprocess.run([arch.tool('gcc'), *flags, '-MM', *inputs], cwd=ROOT,
                            check=True, capture_output=True, text=True).stdout
    found.update((ROOT/word).resolve() for word in listed.replace('\\\n', ' ').split() if not word.endswith(':'))
    for directory in ('sdk', 'programs/browser', 'tools/browser/native-port',
                      'third_party/publicsuffix'):
        found.update(path.resolve() for path in (ROOT/directory).rglob('*') if path.is_file())
    ca_bundle = ROOT/'third_party/ca-certificates/mozilla.pem'
    if ca_bundle.is_file():
        found.add(ca_bundle.resolve())
    return sorted(found)


def signature():
    """A digest of sources(): their paths in the checkout and their bytes."""
    digest = hashlib.sha256()
    for path in sources():
        name, content = str(path.relative_to(ROOT)).encode(), path.read_bytes()
        digest.update(len(name).to_bytes(4, 'little') + name + len(content).to_bytes(8, 'little') + content)
    return digest.hexdigest()


def files():
    update = runtime.build_program(UPDATE, runtime.BASE/'update',
                                   ['mbedtls', 'mbedx509', 'mbedcrypto'], includes=update_includes())
    return {'/bin/update': update, **shell.files()}
