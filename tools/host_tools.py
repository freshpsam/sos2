"""Locate installed build tools and prepare persistent emulator images."""
import os
from pathlib import Path
import shutil
import tempfile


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
