"""The Redmi 2's images, for lk2nd, its bootloader (docs/redmi2.md): boot.img, a session in RAM
for fastboot boot, and the installed system. With STORAGE=persistent, boot-persistent.img
alone, a session that keeps its data on a partition of its own.

lk2nd starts an Android boot image whose device tree follows the kernel."""
import os

from tools.host import ROOT
from tools.package import android, release

# A full boot partition's ramdisk ends within the 90 MiB of RAM that lk2nd
# maps (kernel/boot/layout.h).
ADDRESSES = dict(kernel_address=0x80008000, ramdisk_address=0x82000000, second_address=0x80f00000,
                 tags_address=0x81e00000)
# The framebuffer comes in the panel's own format, and away from where the
# ramdisk goes: lk2nd's lies at 0x83200000.
COMMAND_LINE = b'lk2nd.pass-simplefb=autorefresh,relocate'


def package(files, name):
    persistent = os.environ.get('STORAGE') == 'persistent'
    if persistent:
        del files[b'/system/storage-mode']
    wifi = release.folder('REDMI2_WIFI_FIRMWARE', 'third_party/firmware/redmi2')
    # wcnss.mdt holds segments 00 and 01.
    segments = {path.name for path in wifi.glob('wcnss.b*')} - {'wcnss.b00', 'wcnss.b01'} if wifi else ()
    files |= release.firmware('wcnss', wifi, ('wcnss.mdt', *sorted(segments), 'WCNSS_qcom_wlan_nv.bin'))
    files |= release.firmware('adreno', release.folder('REDMI2_ADRENO_FIRMWARE', 'third_party/firmware/adreno'),
                              ('a300_pm4.fw', 'a300_pfp.fw', 'LICENSE.qcom.txt', 'NOTICE.txt'))
    files |= release.wifi_profile('redmi2')
    kernel = b''.join((ROOT/f'build/kernel/redmi2/{part}').read_bytes() for part in ('kernel.img', 'boot.dtb'))
    image = android.maker('redmi2', kernel, files, name=b'sos2-redmi2', **ADDRESSES)
    if persistent:
        return {ROOT/'build/redmi2/boot-persistent.img': image(COMMAND_LINE)}
    return {ROOT/'build/redmi2/boot.img': image(COMMAND_LINE + b' sos2.storage=ram'),
            **release.flashed('redmi2', name, image(COMMAND_LINE + b' sos2.storage=installed'), files)}
