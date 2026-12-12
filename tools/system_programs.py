"""System programs shipped beside the browser, and the source stamp checked at packaging."""
import hashlib
from pathlib import Path
import subprocess
import arch
import build_native_runtime as runtime
from targets import updater_header

ROOT = runtime.ROOT
SOURCES_SUFFIX = '.sources'
PROGRAMS = {'updater': ['mbedtls', 'mbedx509', 'mbedcrypto'], 'filer': ['terminal']}


def updater_includes():
    directory = runtime.BASE/'updater'
    updater_header(directory, arch.ARCH)
    return [directory]


def sources():
    """System C sources, their headers, the SDK and the resource bundle packer."""
    found = {ROOT/'tools/runtime_bundle.py', ROOT/'tools/build_native_runtime.py',
             ROOT/'tools/targets.py', Path(__file__).resolve()}
    inputs = [ROOT/'kernel/graphics.c']
    for name in PROGRAMS:
        inputs.extend(runtime.program_sources(ROOT/'programs'/name))
    flags = [*runtime.sdk_flags(), *[f'-I{path}' for path in updater_includes()]]
    listed = subprocess.run([arch.tool('gcc'), *flags, '-MM', *inputs], cwd=ROOT,
                            check=True, capture_output=True, text=True).stdout
    found.update((ROOT/word).resolve() for word in listed.replace('\\\n', ' ').split() if not word.endswith(':'))
    found.update(path.resolve() for path in (ROOT/'sdk').rglob('*') if path.is_file())
    return sorted(found)


def signature():
    """A digest of sources(): their paths in the checkout and their bytes."""
    digest = hashlib.sha256()
    for path in sources():
        name, content = str(path.relative_to(ROOT)).encode(), path.read_bytes()
        digest.update(len(name).to_bytes(4, 'little') + name + len(content).to_bytes(8, 'little') + content)
    return digest.hexdigest()


def files():
    files = {}
    for name, libraries in PROGRAMS.items():
        includes = updater_includes() if name == 'updater' else ()
        files[f'/bin/sos2-{name}'] = runtime.build_program(
            ROOT/'programs'/name, runtime.BASE/name, libraries, includes=includes)
    return files
