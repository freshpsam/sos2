"""The PC's installed system (docs/x64.md): a SATA partition, which starts with the boot image and
as large a staging slot, then an empty data volume; and the UEFI loader for the EFI system
partition."""
import lzma
import struct
import zlib

from tools.host import ROOT
from tools.package import release
from tools.package.resources import compress
from tools.targets import MIB, TARGETS

LOADER, PARTITION = 'SOS2X64.EFI', 'sos2-partition.img'
# boards/pc/image.h. The staging slot ends with the boot control block and logs.
IMAGE_MAGIC, IMAGE_VERSION, PAGE = b'SOS2PCIM', 1, 4096
IMAGE_HEADER, IMAGE_LIMIT = '<8sIIQQQQQII256s', 62 * MIB


def boot_image(kernel, ramdisk):
    """A 4 KiB header, the kernel's ELF and the resources, each on a page."""
    ramdisk_at = release.align(PAGE + len(kernel), PAGE)
    size = release.align(ramdisk_at + len(ramdisk), PAGE)
    if size > IMAGE_LIMIT:
        raise RuntimeError(f'the boot image needs {size} bytes; its slot holds {IMAGE_LIMIT}')
    header = struct.pack(IMAGE_HEADER, IMAGE_MAGIC, IMAGE_VERSION, PAGE, PAGE, len(kernel), ramdisk_at, len(ramdisk),
                         size, zlib.crc32(kernel), zlib.crc32(ramdisk), b'sos2.storage=installed')
    # The header's CRC-32 is over its whole page, itself as zero.
    header += struct.pack('<I', zlib.crc32(header.ljust(PAGE, b'\0')))
    return (header.ljust(PAGE, b'\0') + kernel).ljust(ramdisk_at, b'\0') + ramdisk.ljust(size - ramdisk_at, b'\0')


def notices():
    """The Wi-Fi driver's attribution and its register tables' BSD notice."""
    rtwn = ROOT/'third_party/rtwn'
    notice = (rtwn/'r21a_priv.h').read_bytes().partition(b'*/')[0]
    return (rtwn/'UPSTREAM.md').read_bytes() + b'\n' + notice + b'*/\n'


def package(files, name):
    kernel, loader = ((ROOT/'build/kernel/x64'/file).read_bytes() for file in ('kernel.elf', LOADER))
    image = boot_image(kernel, compress(files))
    partition = image.ljust(2 * TARGETS['x64'].boot_limit, b'\0') + release.userdata()
    installed = {f'{PARTITION}.xz': lzma.compress(partition, preset=6), LOADER: loader, 'rtwn-notices.txt': notices(),
                 TARGETS['x64'].update_file: release.update('x64', name, image)}
    return {ROOT/f'build/x64/{PARTITION}': partition, ROOT/f'build/x64/{LOADER}': loader,
            **release.installation('x64', name, installed, files, (
                'a first install requires a new empty SOS2 partition on a GPT SATA disk and its existing EFI system '
                'partition. Back up the disk and follow docs/x64.md for preparation and boot setup. Verify both '
                'downloads and put them in the same directory. Never write the image to a whole disk or an existing '
                'installation.'),
                [f'xz -dk {PARTITION}.xz', 'make build/host/install-pc',
                 'sudo build/host/install-pc IMAGE_DIR NEW_PARTITION MOUNTED_ESP  # check only'])}
