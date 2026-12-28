"""The Nexus 5's images, for its stock bootloader (docs/nexus5.md): boot.img, a session in RAM for
fastboot boot, and the installed system.

The bootloader starts an Android boot image whose device tree follows the kernel; it picks
the tree by its qcom,msm-id (boards/nexus5/boot.dts)."""
import os

from tools.host import ROOT
from tools.package import android, release

# As in hammerhead's own images. A full boot partition's ramdisk ends below the
# firmware's memory hole (kernel/boot/layout.h).
ADDRESSES = dict(kernel_address=0x00008000, ramdisk_address=0x02900000, second_address=0x00f00000,
                 tags_address=0x02700000)


def wifi_firmware(name, data):
    """Whether this is the BCM4339's firmware, for SDIO, or its board's calibration, a text."""
    if name == 'fw_bcmdhd.bin':
        return b'4339a0' in data and b'/sdio-' in data
    return b'boardtype=' in data and data.isascii()


def package(files, name):
    country = os.environ.get('NEXUS5_WIFI_COUNTRY', 'US')
    if country and not (len(country) == 2 and country.isascii() and country.isalpha() and country.isupper()):
        raise RuntimeError('NEXUS5_WIFI_COUNTRY: two capital letters, such as US, or empty for the firmware\'s own')
    # The GPU starts before the system partition is read (boards/nexus5/gpu.c).
    files |= release.firmware('adreno', release.folder('NEXUS5_ADRENO_FIRMWARE', 'third_party/firmware/adreno'),
                              ('a330_pm4.fw', 'a330_pfp.fw', 'LICENSE.qcom.txt', 'NOTICE.txt'))
    # Without it, Wi-Fi reads the same files from Android's system partition.
    files |= release.firmware('brcm', release.folder('NEXUS5_WIFI_FIRMWARE', 'third_party/firmware/nexus5'),
                              ('fw_bcmdhd.bin', 'bcmdhd.cal'), wifi_firmware)
    files |= release.wifi_profile('nexus5', wpa3=False)
    kernel = b''.join((ROOT/f'build/kernel/nexus5/{part}').read_bytes() for part in ('kernel.img', 'boot.dtb'))
    image = android.maker('nexus5', kernel, files, name=b'sos2-nexus5', **ADDRESSES)
    country = f' sos2.wifi-country={country}'.encode() if country else b''
    return {ROOT/'build/nexus5/boot.img': image(b'sos2.storage=ram' + country),
            **release.flashed('nexus5', name, image(b'sos2.storage=installed' + country), files)}
