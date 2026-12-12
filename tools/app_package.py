"""Native .sos2app packages and the architecture-specific catalog read by Updater."""
from dataclasses import dataclass
import hashlib
import mmap
from pathlib import Path
import re
import struct
import zlib

from runtime_bundle import ELF, PackagingError, bundle_files, sorb, static_executable

ROOT = Path(__file__).resolve().parents[1]
# include/app_store.h and include/userdata.h. Each executable follows the icon.
HEADER = struct.Struct('<8sII16s16sIIIII32s')
HEADER_SIZE = 512
ICON_SIZE = 48
ICON_BYTES = ICON_SIZE * ICON_SIZE * 4
PROGRAM_OFFSET = HEADER_SIZE + ICON_BYTES
PACKAGE_MAX = 0x7fffffff
INDEX_HEADER = 'SOS2 apps 1'
INDEX_MAX = 8192  # programs/updater/updater.c


def target_abi(arch):
    declarations = (ROOT / 'include/user_abi.h').read_text()
    revision = int(re.search(r'^#define USER_ABI_REVISION (\d+)$', declarations, re.M)[1])
    # The original ARM32 ABI predates the machine tag in the high 16 bits.
    machine = 0 if arch == 'arm32' else ELF[arch][1]
    return (machine << 16) | revision


def validate_id(app_id):
    if not re.fullmatch(r'[a-z0-9-]{1,15}', app_id):
        raise PackagingError(f'invalid app id {app_id!r}, expected 1–15 lowercase letters, digits or hyphens')


def validate_name(name):
    if not isinstance(name, str) or not re.fullmatch(r'[ -~]{1,12}', name):
        raise PackagingError(f'invalid launcher name {name!r}, expected 1–12 printable ASCII characters')


@dataclass(frozen=True)
class Entry:
    id: str
    abi: int
    size: int
    digest: str
    name: str


def parse_index(data):
    if len(data) > INDEX_MAX or not data.endswith(b'\n'):
        raise PackagingError('app catalog is too large or incomplete')
    lines = data.decode('ascii').splitlines()
    if not lines or lines[0] != INDEX_HEADER:
        raise PackagingError('invalid app catalog header')
    entries = {}
    for line in lines[1:]:
        app_id, abi, size, digest, name = line.split(' ', 4)
        validate_id(app_id)
        validate_name(name)
        if (app_id in entries or not abi.isdecimal() or not 0 < int(abi) <= 0xffffffff or
                not size.isdecimal() or not PROGRAM_OFFSET < int(size) <= PACKAGE_MAX or
                not re.fullmatch(r'[0-9a-f]{64}', digest)):
            raise PackagingError(f'invalid catalog entry for {app_id}')
        entries[app_id] = Entry(app_id, int(abi), int(size), digest, name)
    return entries


def index_bytes(entries):
    lines = [INDEX_HEADER]
    for app in sorted(entries.values(), key=lambda item: item.id):
        lines.append(f'{app.id} {app.abi} {app.size} {app.digest} {app.name}')
    data = ('\n'.join(lines) + '\n').encode('ascii')
    if len(data) > INDEX_MAX:
        raise PackagingError(f'app catalog exceeds the updater limit of {INDEX_MAX} bytes')
    return data


def write_package(path, app_id, name, icon, executable, arch):
    """Stream the ELF from the SDK into a package and return its catalog entry."""
    validate_id(app_id)
    validate_name(name)
    size = executable.stat().st_size
    total = PROGRAM_OFFSET + size
    if len(icon) != ICON_BYTES or size < 64 or total > PACKAGE_MAX:
        raise PackagingError(f'{app_id}: invalid icon or program size for an SOS2 package')
    abi = target_abi(arch)
    with executable.open('rb') as program, path.open('w+b') as out:
        with mmap.mmap(program.fileno(), 0, access=mmap.ACCESS_READ) as image:
            static_executable(image, ELF[arch], app_id, 'build the app with the target SDK')
        out.write(bytes(HEADER_SIZE))
        out.write(icon)
        payload = hashlib.sha256(icon)
        while chunk := program.read(1024 * 1024):
            payload.update(chunk)
            out.write(chunk)
        fields = HEADER.pack(b'SOS2APP1', 1, abi, app_id.encode(), name.encode(),
                             HEADER_SIZE, ICON_BYTES, PROGRAM_OFFSET, size, total, payload.digest())
        out.seek(0)
        out.write(fields + struct.pack('<I', zlib.crc32(fields)))
        out.seek(0)
        digest = hashlib.file_digest(out, 'sha256').hexdigest()
    return Entry(app_id, abi, total, digest, name)


def preview_files(directory, app, arch):
    """Read one checked package as the three files the RAM desktop discovers."""
    path = directory / f'{app.id}.sos2app'
    if path.stat().st_size != app.size or app.size > 256 * 1024 * 1024:
        raise PackagingError(f'{path}: incorrect size or too large for the RAM preview')
    data = path.read_bytes()
    if app.abi != target_abi(arch) or hashlib.sha256(data).hexdigest() != app.digest:
        raise PackagingError(f'{path} differs from the target ABI or catalog')
    fields = HEADER.unpack_from(data)
    if (fields[:10] != (b'SOS2APP1', 1, app.abi, app.id.encode().ljust(16, b'\0'),
                        app.name.encode().ljust(16, b'\0'), HEADER_SIZE, ICON_BYTES,
                        PROGRAM_OFFSET, len(data) - PROGRAM_OFFSET, len(data)) or
            zlib.crc32(data[:HEADER.size]) != struct.unpack_from('<I', data, HEADER.size)[0] or
            hashlib.sha256(memoryview(data)[HEADER_SIZE:]).digest() != fields[10]):
        raise PackagingError(f'{path}: invalid SOS2 app package')
    program = data[PROGRAM_OFFSET:]
    static_executable(program, ELF[arch], app.id, 'rebuild its package')
    prefix = f'/apps/{app.id}/'.encode()
    return {prefix + b'name': app.name.encode(), prefix + b'icon': data[HEADER_SIZE:PROGRAM_OFFSET],
            prefix + b'program': program}


def ram_preview(engine, catalog, selected, output, arch):
    """Compose a disposable QEMU initrd for a RAM session using already-built packages."""
    entries = parse_index((catalog/'index.txt').read_bytes())
    if selected and selected not in entries:
        raise PackagingError(f'{selected} is absent from {catalog}; build it with make apps APP={selected} ARCH={arch}')
    if not entries:
        return engine
    files = {name: data for name, data in bundle_files(engine.read_bytes()).items()
             if not name.startswith(b'/apps/')}
    limit = 256 * 1024 * 1024  # maximum expanded runtime bundle
    total = engine.stat().st_size
    shown = 0
    for app in ([entries[selected]] if selected else entries.values()):
        # Leave space for the three page-aligned files and their table entries.
        cost = app.size + 4 * 4096
        if shown == 10 or len(files) + 3 > 128 or total + cost > limit:
            if selected:
                raise PackagingError(f'{app.id} exceeds the RAM preview capacity; install it on persistent storage')
            print(f'Skipping {app.id} in the RAM preview (dock or bundle full)', flush=True)
            continue
        files.update(preview_files(catalog, app, arch))
        total += cost
        shown += 1
    image = sorb(files)
    if len(image) > limit:
        raise PackagingError('RAM preview exceeds the resource limit; select one app with APP=id')
    output.write_bytes(image)
    return output
