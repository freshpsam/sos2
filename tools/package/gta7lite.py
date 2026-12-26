"""The Galaxy Tab A7 Lite's images, for LK, its bootloader (docs/gta7lite.md): boot.img, a
session in RAM, and the installed system; boot.tar and vbmeta-disabled.tar are for odin4.

LK starts an Android boot image, version 2, and an unlocked tablet's only once the stock
vbmeta has verification disabled. From the stock boot image come the addresses, the command
line and the device trees, of which LK picks one and completes it."""
import gzip
import io
import struct
import tarfile

from tools.host import ROOT
from tools.package import android, release

KERNEL_ADDRESS = 0x40080000
# LK starts a 64-bit kernel only with this switch in the command line.
BOOTOPT = b'bootopt=64S3,32N2,64N2'
# Samsung's trailer, without which LK warns at boot.
TRAILER = b'SEANDROIDENFORCE'
VBMETA_FLAGS, VERIFICATION_DISABLED = 120, 2
# The connectivity subsystem's code and ROM patch (boards/gta7lite/connsys.c),
# then Wi-Fi's (wifi.c).
WIFI = ('soc1_0_ram_mcu_1_1_hdr.bin', 'soc1_0_ram_wifi_1_1_hdr.bin', 'soc1_0_ram_bt_1_1_hdr.bin',
        'soc1_0_patch_mcu_1_1_hdr.bin', 'WIFI_RAM_CODE_soc1_0_1_1.bin')


def stock_boot(data):
    """What SOS2's images take from the stock one, as android.image's arguments, and its command line."""
    (magic, kernel_size, kernel_address, ramdisk_size, ramdisk_address, _, second_address, tags_address, page, version,
     os_version, name, command_line, _, extra) = struct.unpack_from(android.HEADER, data)
    command_line = command_line.rstrip(b'\0')
    if ((magic, kernel_address, page, version) != (b'ANDROID!', KERNEL_ADDRESS, android.PAGE, 2) or
            BOOTOPT not in command_line.split()):
        raise RuntimeError("the stock boot.img is not the SM-T220's")
    *_, dtb_size, dtb_address = struct.unpack_from(android.VERSION_2, data, struct.calcsize(android.HEADER))
    start = android.PAGE + release.align(kernel_size, android.PAGE) + release.align(ramdisk_size, android.PAGE)
    return dict(kernel_address=kernel_address, ramdisk_address=ramdisk_address, second_address=second_address,
                tags_address=tags_address, name=name, extra=extra, os_version=os_version,
                dtb=data[start:start + dtb_size], dtb_address=dtb_address), command_line


def disabled(vbmeta):
    """The stock vbmeta with Android Verified Boot's verification off."""
    flags, = struct.unpack_from('>I', vbmeta, VBMETA_FLAGS)
    if vbmeta[:4] != b'AVB0':
        raise RuntimeError("the stock vbmeta.img is not the SM-T220's")
    return vbmeta[:VBMETA_FLAGS] + struct.pack('>I', flags | VERIFICATION_DISABLED) + vbmeta[VBMETA_FLAGS + 4:]


def tar(name, data):
    """A tar of one partition's image, as odin4 -a takes it."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode='w', format=tarfile.USTAR_FORMAT) as archive:
        info = tarfile.TarInfo(name)
        info.size = len(data)
        archive.addfile(info, io.BytesIO(data))
    return out.getvalue()


def package(files, name):
    stock = release.folder('GTA7LITE_STOCK', 'third_party/firmware/gta7lite')
    if not stock:
        raise RuntimeError("the tablet's boot images need its stock boot.img and vbmeta.img")
    touch = release.folder('GTA7LITE_TOUCH_FIRMWARE', stock/'touch')
    files |= release.firmware('novatek', touch, sorted(path.name for path in touch.glob('*_fw.bin')) if touch else ())
    files |= release.firmware('connsys', release.folder('GTA7LITE_WIFI_FIRMWARE', stock/'wifi'), WIFI,
                              lambda name, data: not name.startswith('soc1_0_') or data[16:20] == b'ALPS')
    files |= release.wifi_profile('gta7lite')
    # LK wants gzip. Stored blocks let the installed kernel start the same
    # image for a trial without an inflater (kernel/boot/arm_trial.c).
    kernel = gzip.compress((ROOT/'build/kernel/gta7lite/kernel.img').read_bytes(), 0, mtime=0)
    fields, command_line = stock_boot((stock/'boot.img').read_bytes())
    vbmeta = disabled((stock/'vbmeta.img').read_bytes())
    image = android.maker('gta7lite', kernel, files, trailer=TRAILER, **fields)
    boot = image(command_line)
    images = {'boot.img': boot, 'boot.tar': tar('boot.img', boot), 'vbmeta-disabled.tar': tar('vbmeta.img', vbmeta)}
    install = ['heimdall flash --vbmeta vbmeta-disabled.img --userdata userdata.img --boot flash-boot.img']
    return {**{ROOT/f'build/gta7lite/{file}': data for file, data in images.items()},
            **release.flashed('gta7lite', name, image(b'sos2.storage=installed ' + command_line), files, install,
                              **{'vbmeta-disabled.img': vbmeta})}
