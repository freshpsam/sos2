"""What the packagers share: make variables of the devices, the update package and the installed
system's files for make publish."""
from datetime import datetime, timezone
import hashlib
import json
import os
import re
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

from tools.host import ROOT
from tools.targets import TARGETS

UPDATE_HEADER, UPDATE_VERSION = 4096, 2
FASTBOOT = ('fastboot erase userdata', 'fastboot flash userdata userdata.img', 'fastboot flash boot flash-boot.img',
            'fastboot reboot')


def git(*command, data=None, **variables):
    """Git's output, for this input and with these variables."""
    # No optional locks: nothing here may rewrite the checkout's index.
    return subprocess.run(['git', '--no-optional-locks', *command], cwd=ROOT, env=os.environ | variables, input=data,
                          check=True, capture_output=True).stdout.decode().strip()


def default_name():
    """A build's name: the time (UTC) and commit, with + when the checkout has changes."""
    stamp = datetime.now(timezone.utc).strftime('%Y-%m-%d %H:%M')
    try:
        return f"{stamp} {git('rev-parse', '--short=7', 'HEAD')}{'+' if git('status', '--porcelain', '-uno') else ''}"
    except (OSError, subprocess.CalledProcessError):
        return stamp


def align(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def folder(variable, default):
    """The folder of firmware that a make variable names, or None with a note."""
    name = os.environ.get(variable, default)
    if name and (ROOT/name).is_dir():
        return ROOT/name
    print(f'{variable}: no folder {name!r}; the image goes without its firmware')
    return None


def firmware(place, source, names, valid=lambda name, data: True):
    """The named files of a firmware folder, for the system's folder /firmware/<place>."""
    files = {}
    for name in names if source else ():
        data = (source/name).read_bytes()
        if not data or not valid(name, data):
            raise RuntimeError(f'{source/name} is not the firmware it should be')
        files[f'/firmware/{place}/{name}'.encode()] = data
    return files


def wifi_profile(device, wpa3=True):
    """The network a device joins at boot, made by tools/package/wifi.py. The image then holds its key."""
    path = os.environ.get(f'{device.upper()}_WIFI_PROFILE')
    if not path:
        return {}
    data = (ROOT/path).read_bytes()
    if len(data) != 160 or data[:4] != b'SOWF':
        raise RuntimeError(f'{path} is not a Wi-Fi profile from tools.package.wifi')
    if data[6] == 2 and not wpa3:
        raise RuntimeError(f"the {TARGETS[device].title}'s Wi-Fi firmware has no WPA3")
    return {b'/system/wifi-profile': data}


def with_jsc(command_line, device):
    """A boot command line with DEVICE_JSC, JavaScriptCore options for every page. The kernel keeps 127
    bytes of them, and 255 of all sos2.* arguments."""
    options = os.environ.get(f'{device.upper()}_JSC')
    if not options:
        return command_line
    if len(options) > 127 or not all('!' <= c <= '~' for c in options) or len(command_line) + 10 + len(options) > 255:
        raise RuntimeError(f'{device.upper()}_JSC: at most 127 printable characters without spaces')
    return command_line + b' sos2.jsc=' + options.encode()


def with_scale(command_line, device):
    """A boot command line with DEVICE_SCALE, sos2.scale= (docs/manual.md): at less than the screen's own,
    the desktop and its pages draw fewer pixels and the screen shows them enlarged. The kernel stops at a
    value it cannot read, so only what it reads gets in."""
    scale = os.environ.get(f'{device.upper()}_SCALE')
    if not scale:
        return command_line
    number = re.fullmatch(r'[0-9]{1,2}(\.[0-9]{1,3})?', scale)
    if scale != 'native' and not (number and float(scale) >= 1) or len(command_line) + 12 + len(scale) > 255:
        raise RuntimeError(f'{device.upper()}_SCALE: native, or a number from 1 with up to three decimals')
    return command_line + b' sos2.scale=' + scale.encode()


def update(device, release, image):
    """A system update: a 4 KiB header (struct user_update_header in sdk/include/user_abi.h), then the
    image, in whole pages of a boot image's."""
    image = image.ljust(align(len(image), 2048), b'\0')
    header = struct.pack('<8sII16s48sII32sI', b'SOS2UPDT', UPDATE_VERSION, UPDATE_HEADER,
                         TARGETS[device].board.encode(), release.encode(), UPDATE_HEADER, len(image),
                         hashlib.sha256(image).digest(), UPDATE_HEADER + len(image))
    return (header + struct.pack('<I', zlib.crc32(header))).ljust(UPDATE_HEADER, b'\0') + image


def userdata():
    """An empty data volume, which the kernel grows to its partition or disk."""
    with tempfile.TemporaryDirectory() as directory:
        image = Path(directory)/'userdata.img'
        subprocess.run([ROOT/'build/host/mkfs', '--userdata', image, '2'], check=True, stdout=subprocess.DEVNULL)
        return image.read_bytes()


def installation(device, release, files, contents, first_install, commands):
    """build/DEVICE-install, which make publish publishes: these files, and install.json, which lists
    them with the first installation's commands. contents are the system's files."""
    manifest = {
        'release': release, 'board': TARGETS[device].board,
        'wifi_firmware': any(name.startswith((b'/firmware/wcnss/', b'/firmware/brcm/', b'/firmware/connsys/'))
                             for name in contents),
        'wifi_profile': b'/system/wifi-profile' in contents,
        'first_install': first_install, 'flash': list(commands),
        'files': {name: {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
                  for name, data in files.items()}}
    files = files | {'install.json': (json.dumps(manifest, indent=2) + '\n').encode()}
    return {ROOT/f'build/{device}-install/{name}': data for name, data in files.items()}


def flashed(device, release, boot, contents, commands=FASTBOOT, **others):
    """installation() of a phone or tablet, whose boot partition takes the whole system."""
    print(f'{TARGETS[device].boot_limit - len(boot)} bytes free in the boot partition')
    return installation(device, release, {
        'flash-boot.img': boot, TARGETS[device].update_file: update(device, release, boot), 'userdata.img': userdata(),
        **others}, contents, 'a fresh installation replaces all existing userdata. Back up your files and verify the '
        'image hashes before flashing.', commands)
