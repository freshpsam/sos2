"""What the build scripts do with files, downloads and programs of this computer."""
import hashlib
import os
from pathlib import Path
import platform
import shutil
import tempfile
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]


def host_arch():
    """The system this machine runs natively, the default ARCH: x64 on
    x86-64, arm64 on AArch64 (Apple silicon included), else arm32."""
    machine = platform.machine().lower()
    return {'x86_64': 'x64', 'amd64': 'x64', 'aarch64': 'arm64', 'arm64': 'arm64'}.get(machine, 'arm32')


def find_tool(name):
    """A tool's path, from the variable of its name in capitals (BISON) or PATH, or None."""
    return os.environ.get(name.upper()) or shutil.which(name)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def copy_if_changed(source, destination):
    """Copy a file, unless the destination holds the same already: nothing built from it is rebuilt."""
    if not destination.is_file() or source.read_bytes() != destination.read_bytes():
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)


def write_if_changed(path, text):
    """Write a text, unless the file holds it already: nothing built from it is rebuilt."""
    if not path.is_file() or path.read_text() != text:
        write_outputs([(path, text.encode())])


def download(url, path, sha256):
    """Fetch a pinned file, unless a verified copy exists. The old file stays until the new one has
    been verified."""
    if path.is_file() and digest(path) == sha256:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f'.{path.name}-', dir=path.parent) as directory:
        pending = Path(directory)/path.name
        with urlopen(url, timeout=45) as source, pending.open('wb') as output:
            shutil.copyfileobj(source, output)
        if digest(pending) != sha256:
            raise RuntimeError(f'{url} is not the pinned file')
        pending.replace(path)


def write_outputs(outputs):
    """Write files, given as [(path, content)]: content is bytes or a function that writes the path it is given.
    A script (#!) becomes executable. All are made beside their places before the first is renamed into its own."""
    made = []
    try:
        for path, content in outputs:
            path.parent.mkdir(parents=True, exist_ok=True)
            pending = path.with_name(f'.{path.name}.{os.getpid()}')
            made.append((pending, path))
            if callable(content):
                content(pending)
            else:
                pending.write_bytes(content)
                if content.startswith(b'#!'):
                    pending.chmod(0o755)
        for pending, path in made:
            pending.replace(path)
    finally:
        for pending, _ in made:
            pending.unlink(missing_ok=True)
