"""Android boot image and DTB formats shared by the mobile targets."""
import hashlib
import re
import struct

from runtime_bundle import ELF_ARM32, PackagingError, SHARED_CODE, bundle_files, static_executable
from system_image import app_ids, sorb, validate_release

PAGE_SIZE = 2048
MAX_DTB_SIZE = 1024 * 1024


def align(value, alignment):
    return (value + alignment - 1) & ~(alignment - 1)


def validate_arm32_kernel(kernel, elf, base, limit, device):
    """Validate a flat ARM-state image with the zImage header used to locate its DTB.

    The image is the ELF's file contents linked at base, and its memory ends
    below limit, where the loader copies the DTB. lk2nd 23.1 forces
    DDR_START+0x8000 for ARM32 and reads the appended DTB offset at 0x2c
    (platform/msm8916/include/platform/iomap.h and
    platform/msm_shared/dev_tree.c); the Nexus 5's bootloader, also LK, the
    same at 0x8000. The payload has no decompressor. Returns the kernel's
    allocation in whole pages.
    """
    if len(kernel) < 64 or struct.unpack_from("<I", kernel, 0x24)[0] != 0x016F2818:
        raise PackagingError("kernel must contain an ARM32 zImage-shaped header")
    if struct.unpack_from("<II", kernel, 0x28) != (0, len(kernel)):
        raise PackagingError("ARM32 header must identify the raw file end as its appended DTB offset")
    if kernel[8:16] != bytes(8) or kernel[56:60] == b"ARM\x64":
        raise PackagingError("ARM32 header conflicts with lk2nd's ARM64 header inspection")
    branch = struct.unpack_from("<I", kernel)[0]
    displacement = branch & 0xFFFFFF
    if displacement & 0x800000:
        displacement -= 1 << 24
    if branch >> 24 != 0xEA or not 64 <= 8 + displacement * 4 < len(kernel):
        raise PackagingError("ARM32 entry must branch in ARM state past its image header")
    if len(elf) < 52 or elf[:7] != b"\x7fELF\x01\x01\x01":
        raise PackagingError("--elf must be a little-endian ELF32 file for ARM32")
    fields = struct.unpack_from("<HHIIIIIHHHHHH", elf, 16)
    elf_type, machine, version, entry, phoff = fields[:5]
    flags, ehsize, phentsize, phnum = fields[6:10]
    if (elf_type, machine, version, entry, ehsize) != (2, 40, 1, base, 52):
        raise PackagingError(f"ELF is not an ARM executable linked for the {device} at 0x{base:08x}")
    if flags & 0xFF000000 != 0x05000000 or flags & 0x400:
        raise PackagingError("ARM32 ELF must use EABI5 without the hard-float calling convention")
    if phentsize != 32 or not 1 <= phnum <= 64 or phoff + phentsize * phnum > len(elf):
        raise PackagingError("invalid ELF program header table")
    expected = bytearray(len(kernel))
    written = bytearray(len(kernel))
    first, file_end, memory_end = None, 0, base
    for index in range(phnum):
        kind, offset, vaddr, paddr, filesz, memsz, _, _ = struct.unpack_from(
            "<8I", elf, phoff + index * phentsize
        )
        if kind != 1 or memsz == 0:
            continue
        if (vaddr != paddr or paddr < base or filesz > memsz
                or paddr + memsz > limit or offset + filesz > len(elf)):
            raise PackagingError("ARM32 ELF load segment is outside the kernel's reserved allocation")
        memory_end = max(memory_end, paddr + memsz)
        if not filesz:
            continue
        start = paddr - base
        end = start + filesz
        if end > len(kernel) or any(written[start:end]):
            raise PackagingError("ELF file segments overlap or exceed the raw image")
        expected[start:end] = elf[offset:offset + filesz]
        written[start:end] = b"\x01" * filesz
        first = paddr if first is None else min(first, paddr)
        file_end = max(file_end, end)
    if first != base or file_end != len(kernel) or expected != kernel:
        raise PackagingError(f"raw kernel does not match the supplied {device} ELF")
    return align(memory_end - base, PAGE_SIZE)


def parse_dtb(data, *, max_size=MAX_DTB_SIZE):
    """Parse bounded FDT v17 data, rejecting ambiguous nodes/properties/trailers."""
    if len(data) < 40 or len(data) > max_size:
        raise PackagingError("DTB size is outside the accepted range")
    magic, total, off_struct, off_strings, off_reserve, version, last, _, strings_len, struct_len = (
        struct.unpack_from(">10I", data)
    )
    if magic != 0xD00DFEED or total != len(data) or version != 17 or last > 17:
        raise PackagingError("expected exactly one complete FDT v17 blob")
    if (off_reserve < 40 or off_reserve % 8 or off_struct % 4
            or off_struct < off_reserve + 16 or struct_len < 12
            or off_struct + struct_len > off_strings
            or off_strings + strings_len > total):
        raise PackagingError("invalid DTB block layout")
    cursor = off_reserve
    while cursor + 16 <= off_struct:
        address, size = struct.unpack_from(">QQ", data, cursor)
        cursor += 16
        if not address and not size:
            break
    else:
        raise PackagingError("DTB memory reservation map is unterminated")
    strings = data[off_strings:off_strings + strings_len]
    cursor, limit = off_struct, off_struct + struct_len
    nodes, stack = {}, []
    ended = False
    while cursor + 4 <= limit:
        token = struct.unpack_from(">I", data, cursor)[0]
        cursor += 4
        if token == 1:
            end = data.find(b"\0", cursor, limit)
            if end < 0:
                raise PackagingError("unterminated DTB node name")
            try:
                name = data[cursor:end].decode("ascii")
            except UnicodeDecodeError as exc:
                raise PackagingError("non-ASCII DTB node name") from exc
            if "/" in name or (not stack and (name or nodes)) or (stack and not name):
                raise PackagingError("invalid DTB node name or multiple roots")
            path = "/" if not stack else stack[-1].rstrip("/") + "/" + name
            if path in nodes or len(stack) >= 32:
                raise PackagingError("duplicate or too deeply nested DTB node")
            nodes[path] = {}
            stack.append(path)
            cursor = align(end + 1, 4)
        elif token == 2:
            if not stack:
                raise PackagingError("unbalanced DTB node end")
            stack.pop()
        elif token == 3:
            if not stack or cursor + 8 > limit:
                raise PackagingError("invalid DTB property header")
            length, nameoff = struct.unpack_from(">II", data, cursor)
            cursor += 8
            nameend = strings.find(b"\0", nameoff)
            if nameoff >= len(strings) or nameend < 0 or cursor + length > limit:
                raise PackagingError("invalid DTB property bounds")
            try:
                name = strings[nameoff:nameend].decode("ascii")
            except UnicodeDecodeError as exc:
                raise PackagingError("non-ASCII DTB property name") from exc
            if not name or name in nodes[stack[-1]]:
                raise PackagingError("empty or duplicate DTB property name")
            nodes[stack[-1]][name] = data[cursor:cursor + length]
            cursor = align(cursor + length, 4)
        elif token == 4:
            continue
        elif token == 9:
            if stack or cursor != limit:
                raise PackagingError("DTB structure ends early or contains trailing data")
            ended = True
            break
        else:
            raise PackagingError("unknown DTB token")
    if not ended or "/" not in nodes:
        raise PackagingError("incomplete DTB structure")
    return nodes


def android_image(payload, cmdline, ramdisk, kernel_address, ramdisk_address, second_address, tags_address, name):
    """An Android boot v0 image of 2 KiB pages: header, payload, ramdisk,
    with the addresses the loader puts them at."""
    if len(cmdline) >= 512:
        raise PackagingError("boot command line exceeds the Android header's 512 bytes")
    digest = hashlib.sha1()
    digest.update(payload)
    digest.update(struct.pack("<I", len(payload)))
    digest.update(ramdisk)
    digest.update(struct.pack("<I", len(ramdisk)))
    digest.update(struct.pack("<I", 0))  # Empty second-stage payload.
    header = struct.pack(
        "<8s10I16s512s32s1024s", b"ANDROID!", len(payload), kernel_address,
        len(ramdisk), ramdisk_address, 0, second_address, tags_address, PAGE_SIZE, 0, 0,
        name, cmdline, digest.digest(), b"",
    )
    image = header.ljust(PAGE_SIZE, b"\0") + payload
    image = image.ljust(align(len(image), PAGE_SIZE), b"\0")
    image += ramdisk
    return image.ljust(align(len(image), PAGE_SIZE), b"\0")


def android_ramdisk(image):
    """The ramdisk of an image from android_image."""
    kernel_size, _, ramdisk_size = struct.unpack_from("<3I", image, 8)
    start = PAGE_SIZE + align(kernel_size, PAGE_SIZE)
    return image[start:start + ramdisk_size]


def with_jsc_options(cmdline, options):
    if options is None:
        return cmdline
    if not options or len(options) > 127 or not all('!' <= c <= '~' for c in options):
        raise PackagingError('JavaScriptCore options are 1-127 printable ASCII characters without spaces')
    prefix = cmdline + b' sos2.jsc='
    # The kernel keeps 255 bytes of sos2.* arguments from /chosen/bootargs,
    # and installed updaters check that the image's whole line fits in them.
    available = 255 - len(prefix)
    if len(options) > available:
        raise PackagingError(f'JavaScriptCore options exceed the {available} bytes left in the boot command line')
    return prefix + options.encode('ascii')


def qcom_resource_bundle(data,extra_files=None,ram_only=False,release=None,strip_apps=False):
    """The SORB for a Qualcomm ARM32 phone: a checked native bundle plus optional private
    board resources and the release name, /system/release. strip_apps leaves
    out every app, for the phone, which then needs the system's updater."""
    files=bundle_files(data)
    stripped=False
    if strip_apps:
        for name in ('/bin/sos2-updater','/bin/sos2-filer'):
            static_executable(files.get(name.encode(),b''),ELF_ARM32,name,'run make engine')
        for app_id in app_ids(files):
            for name in [name for name in files if name.startswith(f'/apps/{app_id}/'.encode())]:
                del files[name]
                stripped=True
    if b'/system/storage-mode' in files:
        raise PackagingError('select storage mode explicitly; input bundle already contains a storage policy')
    if b'/system/release' in files:
        raise PackagingError('input bundle already names a release')
    if ram_only:files[b'/system/storage-mode']=b'RAM1'
    if release is not None:files[b'/system/release']=validate_release(release)
    for name in SHARED_CODE:
        static_executable(files.get(name,b''),ELF_ARM32,name.decode(),'run make engine')
    if extra_files:
        for name,content in extra_files.items():
            radio=name==b'/system/wifi-profile' or re.fullmatch(rb'/firmware/wcnss/(?:wcnss\.(?:mdt|b[0-9]{2})|WCNSS_qcom_wlan_nv\.bin)',name)
            adreno=re.fullmatch(rb'/firmware/adreno/(?:a300_(?:pm4|pfp)\.fw|LICENSE\.qcom\.txt|NOTICE\.txt)',name)
            if not radio and not adreno:raise PackagingError('unexpected board resource')
            if name in files:raise PackagingError('board resources already exist in the input bundle')
            if len(name)>=128 or not content:raise PackagingError('invalid board resource')
            files[name]=content
    gpu_files={name:content for name,content in files.items() if name.startswith(b'/firmware/adreno/')}
    if gpu_files:
        from adreno_firmware import FILES as GPU_FILES, validate as validate_gpu
        expected={('/firmware/adreno/'+name).encode() for name in GPU_FILES}
        if set(gpu_files)!=expected:raise PackagingError('Adreno requires both firmware files and their notices')
        try:
            for name,content in gpu_files.items():validate_gpu(name.decode().rsplit('/',1)[1],content)
        except ValueError as error:raise PackagingError(str(error)) from error
    if extra_files or ram_only or release is not None or stripped:
        data=sorb(files)
    if len(data)>256*1024*1024:
        raise PackagingError('expanded native resources exceed the kernel limit')
    return data
