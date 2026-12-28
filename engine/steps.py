"""The steps of a build. A file whose contents stay keeps its time, so that nothing
which follows it is built again."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

from engine.arch import ARCH, JOBS, OUT, SYSROOT, tool
from tools.host import ROOT, digest


@contextmanager
def locked(path):
    """Wait for another build that holds the lock file path, then hold it."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('w') as file:
        fcntl.flock(file, fcntl.LOCK_EX)
        yield


def run(command, label, cwd=None, **variables):
    """Run a command with its output in logs/LABEL.log; a failure shows the log's end.
    variables are added to the environment."""
    log = OUT/f'logs/{label}.log'
    log.parent.mkdir(parents=True, exist_ok=True)
    print(f'{ARCH} {label}: {log.relative_to(ROOT)}', flush=True)
    with log.open('w') as output:
        result = subprocess.run([str(word) for word in command], cwd=cwd, env={**os.environ, **variables},
                                stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{log.read_text(errors='replace')[-4000:]}\nSee {log}")


def configure(build, command, label, *inputs, keep=False, **variables):
    """Run a configure command in the build folder, unless its last one there was the same,
    with the same variables and inputs (texts it follows). The folder starts empty, or is
    kept for a command that starts over by itself."""
    stamp = build/'.sos2-config'
    signature = json.dumps([[str(word) for word in command], variables, inputs])
    if stamp.is_file() and stamp.read_text() == signature:
        return
    if not keep:
        shutil.rmtree(build, ignore_errors=True)
    build.mkdir(parents=True, exist_ok=True)
    run(command, label, build, **variables)
    stamp.write_text(signature)


def install(command, label, cwd=None, **variables):
    """Run an installer into the sysroot. Upstream's write every file again, some headers
    twice over (generic, then the CPU's own)."""
    before = {path: (digest(path), path.stat()) for path in SYSROOT.rglob('*') if path.is_file()}
    run(command, label, cwd, **variables)
    for path, (checksum, info) in before.items():
        if path.is_file() and path.stat().st_mtime_ns != info.st_mtime_ns and digest(path) == checksum:
            os.utime(path, ns=(info.st_atime_ns, info.st_mtime_ns))


def compile_files(files, folder, *flags, compiler='gcc'):
    """Compile those of the source files that changed since, or whose headers or flags did;
    returns every file's object in folder."""
    folder.mkdir(parents=True, exist_ok=True)

    def one(source):
        output = folder/f'{source.name}.o'
        listed, stamp = output.with_suffix('.d'), output.with_suffix('.command')
        command = [str(word) for word in (tool(compiler), *flags, '-MD', '-c', source, '-o', output)]
        if output.is_file() and stamp.is_file() and stamp.read_text() == shlex.join(command):
            built = output.stat().st_mtime_ns
            if all(os.path.exists(path) and os.stat(path).st_mtime_ns < built
                   for path in listed.read_text().replace('\\\n', ' ').split()[1:]):
                return output
        stamp.unlink(missing_ok=True)
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if result.returncode:
            raise RuntimeError(f'{shlex.join(command)}\n{result.stdout}')
        stamp.write_text(shlex.join(command))
        return output

    with ThreadPoolExecutor(JOBS) as pool:
        return list(pool.map(one, files))


def static_library(library, objects):
    """Make a static library of these objects alone."""
    library.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f'.{library.name}-', dir=library.parent) as folder:
        pending = Path(folder)/library.name
        subprocess.run([tool('ar'), 'rcsD', pending, *objects], check=True)
        if not library.is_file() or digest(library) != digest(pending):
            pending.replace(library)
