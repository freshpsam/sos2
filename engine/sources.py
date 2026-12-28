"""The pinned upstream sources (sources.json) and SOS2's changes to them: patches/NAME.patch
for files upstream has, and port/NAME for whole files of SOS2's own. Every architecture
builds from the same trees, in build/engine/src."""
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import zipfile

from engine.arch import OUT
from engine.steps import locked
from tools.host import ROOT, copy_if_changed, digest, download

ENGINE = Path(__file__).parent
SOURCES = json.loads((ENGINE/'sources.json').read_text())
DOWNLOADS = ROOT/'build/engine/downloads'
TREES = ROOT/'build/engine/src'


def downloaded(name):
    record = SOURCES[name]
    return DOWNLOADS/record.get('archive', record['url'].rsplit('/', 1)[1])


def fetch(*names):
    """Download these sources, or all of them."""
    for name in names or SOURCES:
        download(SOURCES[name]['url'], downloaded(name), SOURCES[name]['sha256'])


def build(name):
    """The folder a source is built in."""
    return OUT/'build'/name


def tree(name):
    """The source's extracted tree with SOS2's changes, brought up to date with them."""
    folder, sha256 = TREES/name, SOURCES[name]['sha256']
    stamp = folder/'.sos2-source'
    with locked(TREES/f'.{name}.lock'):  # another architecture's build may be here
        if not folder.exists():
            extract(name, folder, sha256)
        elif not stamp.is_file() or stamp.read_text().strip() != sha256:
            raise RuntimeError(f'{folder} is not from the pinned source; remove it to extract that')
        apply_patch(name, folder)
        copy_port(name, folder)
    return folder


def extract(name, folder, sha256):
    """Extract a source beside its place, so that an interrupted extraction leaves no partial tree."""
    source = downloaded(name)
    if not source.is_file() or digest(source) != sha256:
        raise RuntimeError(f'{source} is missing or not the pinned file; run make fetch')
    # Its files keep the times in the archive, by which what is left of
    # another version's builds would pass for up to date.
    for old in OUT.parent.glob(f'*/build/{name}'):
        shutil.rmtree(old)
    with tempfile.TemporaryDirectory(prefix=f'.{name}-', dir=folder.parent) as staging:
        if zipfile.is_zipfile(source):
            with zipfile.ZipFile(source) as files:
                files.extractall(staging)
        else:
            with tarfile.open(source) as files:
                files.extractall(staging, filter='data')
        # One folder holds all of it, but TinyCC's files.
        top = list(Path(staging).iterdir())
        fresh = top[0] if len(top) == 1 else Path(staging)/name
        if len(top) != 1:
            fresh.mkdir()
            for path in top:
                path.rename(fresh/path.name)
        (fresh/'.sos2-source').write_text(sha256 + '\n')
        fresh.rename(folder)


def apply_patch(name, folder):
    """Make each file the patch changes from its original, kept in .sos2-original: a changed
    patch writes only the files it changes, and no longer changes."""
    patch, applied, originals = ENGINE/f'patches/{name}.patch', folder/'.sos2-patch', folder/'.sos2-original'
    text = patch.read_bytes() if patch.is_file() else b''
    if text == (applied.read_bytes() if applied.is_file() else b''):
        return
    for line in text.splitlines():
        if line.startswith(b'--- a/'):
            path = line[6:].decode()
            if not (originals/path).is_file():
                copy_if_changed(folder/path, originals/path)
    with tempfile.TemporaryDirectory(prefix=f'.{name}-', dir=folder.parent) as staging:
        shutil.copytree(originals, staging, dirs_exist_ok=True)
        if text:
            result = subprocess.run(['patch', '--batch', '--forward', '--fuzz=0', '-p1', '-i', str(patch)],
                                    cwd=staging, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if result.returncode:
                raise RuntimeError(f'{patch} does not apply:\n{result.stdout[-2000:]}')
        for original in originals.rglob('*'):
            if original.is_file():
                path = original.relative_to(originals)
                copy_if_changed(Path(staging)/path, folder/path)
    applied.write_bytes(text)


def copy_port(name, folder):
    """Copy port/NAME into the tree, and remove what an earlier copy left."""
    port, listed = ENGINE/'port'/name, folder/'.sos2-port'
    files = sorted(path.relative_to(port).as_posix() for path in port.rglob('*') if path.is_file())
    for path in files:
        copy_if_changed(port/path, folder/path)
    if listed.is_file():
        for path in set(listed.read_text().splitlines()) - set(files):
            (folder/path).unlink(missing_ok=True)
    listed.write_text(''.join(f'{path}\n' for path in files))
