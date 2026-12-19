"""Locate installed build tools and prepare persistent emulator images."""
import os
from pathlib import Path
import platform
import shutil
import tempfile


def host_arch():
    """The system this machine runs natively, the default ARCH: x64 on
    x86-64, arm64 on AArch64 (Apple silicon included), else arm32."""
    machine = platform.machine().lower()
    return {'x86_64': 'x64', 'amd64': 'x64', 'aarch64': 'arm64', 'arm64': 'arm64'}.get(machine, 'arm32')


def find_tool(env_var, executable):
    """The tool's path from env_var or PATH, or None."""
    return os.environ.get(env_var) or shutil.which(executable)


def create_if_missing(path, create):
    """Make a complete disk image visible once, even if two launchers start together."""
    if path.is_file():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.sos2-disk-', dir=path.parent) as directory:
        pending = Path(directory) / path.name
        create(pending)
        try:
            os.link(pending, path)
        except FileExistsError:
            if not path.is_file():
                raise


def write_outputs(outputs):
    """Stage the image and manifest together; roll back a failed publication.

    Unique staging names cannot overwrite an adjacent input or another build's
    temporary file. Each replacement is atomic, but the pair is not a
    crash-atomic transaction: consumers must still check the manifest's hash.
    """
    if not outputs:
        return
    for path, _ in outputs:
        if not path.is_symlink() and path.is_dir():
            raise IsADirectoryError(f"Refusing to replace directory: {path}")
    temps = {}
    retained = set()
    try:
        staged = []
        for index, (path, data) in enumerate(outputs):
            parent = path.parent.resolve()
            temp = temps.get(parent)
            if temp is None:
                temp = Path(tempfile.mkdtemp(prefix=".sos2-package-", dir=parent))
                temps[parent] = temp
            pending = temp / f"new-{index}"
            with pending.open("wb") as stream:
                os.fchmod(stream.fileno(), 0o644)
                if isinstance(data, Path):
                    with data.open('rb') as source:
                        shutil.copyfileobj(source, stream, 1024 * 1024)
                else:
                    stream.write(data)
                stream.flush()
                os.fsync(stream.fileno())
            backup = temp / f"old-{index}"
            if path.is_symlink() or path.exists():
                # Preserve the directory entry, including an existing symlink.
                shutil.copy2(path, backup, follow_symlinks=False)
            else:
                backup = None
            staged.append((path, pending, backup, temp))
        published = []
        try:
            for path, pending, backup, temp in staged:
                os.replace(pending, path)
                published.append((path, backup, temp))
        except BaseException:
            recovery_errors = []
            for path, backup, temp in reversed(published):
                try:
                    if backup is None:
                        path.unlink()
                    else:
                        os.replace(backup, path)
                except OSError as exc:
                    retained.add(temp)
                    recovery_errors.append(f"{temp}: {exc}")
            if recovery_errors:
                raise OSError(f"Output recovery failed; backups retained in {'; '.join(recovery_errors)}")
            raise
    finally:
        for temp in temps.values():
            if temp not in retained:
                shutil.rmtree(temp, ignore_errors=True)
