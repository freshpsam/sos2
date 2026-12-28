"""Android boot images, which the phones' and the tablet's bootloaders start."""
import hashlib
import struct

from tools.package.release import align, with_jsc, with_scale
from tools.package.resources import compress
from tools.targets import TARGETS

PAGE = 2048
# The header, and what version 2 adds: a recovery image's size and place, the
# header's size, and the device tree's size and address.
HEADER, VERSION_2 = '<8s10I16s512s32s1024s', '<IQIIQ'


def image(kernel, ramdisk, command_line, *, limit, kernel_address, ramdisk_address, second_address, tags_address,
          name=b'', extra=b'', os_version=0, dtb=None, dtb_address=0, trailer=b''):
    """A boot image of at most limit bytes; with dtb, the device tree's own section, a version 2 one."""
    if len(command_line) >= 512:
        raise RuntimeError('the boot command line exceeds its 512 bytes')
    sections = [kernel, ramdisk, b''] + ([b'', dtb] if dtb else [])
    digest = hashlib.sha1()
    for section in sections:
        digest.update(section + struct.pack('<I', len(section)))
    header = struct.pack(HEADER, b'ANDROID!', len(kernel), kernel_address, len(ramdisk), ramdisk_address, 0,
                         second_address, tags_address, PAGE, 2 if dtb else 0, os_version, name, command_line,
                         digest.digest(), extra)
    if dtb:
        size = struct.calcsize(HEADER) + struct.calcsize(VERSION_2)
        header += struct.pack(VERSION_2, 0, 0, size, len(dtb), dtb_address)
    data = b''.join(section.ljust(align(len(section), PAGE), b'\0') for section in (header, *sections)) + trailer
    if len(data) > limit:
        raise RuntimeError(f'the boot image needs {len(data)} bytes; its partition holds {limit}')
    return data


def maker(device, kernel, files, **fields):
    """What makes a device's boot images from their command lines: image(), with this kernel, a ramdisk of
    these files and these fields."""
    ramdisk = compress(files)
    return lambda command_line: image(kernel, ramdisk, with_scale(with_jsc(command_line, device), device),
                                      limit=TARGETS[device].boot_limit, **fields)
