"""Make the profile of a Wi-Fi network that a device joins at boot (REDMI2_WIFI_PROFILE,
NEXUS5_WIFI_PROFILE, GTA7LITE_WIFI_PROFILE). It holds the network's key, and so does a boot
image made with it."""
import argparse
import getpass
import hashlib
import os
from pathlib import Path
import re
import secrets
import struct

SECURITY = ('open', 'wpa2-psk', 'wpa3-sae')  # enum wifi_security


def profile(ssid, security, password, mac, channel):
    """The record kernel/wifi/setup.c reads."""
    ssid, password = ssid.encode(), password.encode()  # UTF-8 on the air, whatever the locale here
    if not 1 <= len(ssid) <= 32 or b'\0' in ssid:
        raise ValueError('the SSID must have 1-32 bytes')
    least = {'open': 0, 'wpa2-psk': 8, 'wpa3-sae': 1}[security]
    if not least <= len(password) <= 63 or b'\0' in password:
        raise ValueError(f'a {security} password has {least}-63 bytes')
    if not 0 <= channel <= 11:
        raise ValueError('the channel: 1-11, or 0 to scan for it')
    if mac[0] & 1 or not any(mac):
        raise ValueError('the MAC address must be a unicast one')
    key = bytes(32)
    if security == 'wpa2-psk':
        key, password = hashlib.pbkdf2_hmac('sha1', password, ssid, 4096, 32), b''
    return struct.pack('<4s4B6sBx32s32s64s16x', b'SOWF', 2, len(ssid), SECURITY.index(security), channel, mac,
                       len(password), ssid, key, password)


def main():
    parser = argparse.ArgumentParser(prog='python3 -m tools.package.wifi', description=__doc__)
    parser.add_argument('--ssid', required=True)
    parser.add_argument('--security', required=True, choices=SECURITY)
    parser.add_argument('--password-file', type=Path, help='read the password from this file instead of asking for it')
    parser.add_argument('--mac', default=bytes([secrets.randbits(8) & 0xfc | 2, *secrets.token_bytes(5)]).hex(':'),
                        help='the address the device keeps, such as that of its earlier profile (default: a new one)')
    parser.add_argument('--channel', type=int, default=0, help='1-11 (default: scan for it)')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if not re.fullmatch('(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}', args.mac):
        parser.error('--mac: six bytes such as 02:00:00:00:00:01')
    try:
        if args.password_file:
            password = args.password_file.read_text(encoding='utf-8').removesuffix('\n')
        else:
            password = '' if args.security == 'open' else getpass.getpass('Wi-Fi password: ')
        data = profile(args.ssid, args.security, password, bytes.fromhex(args.mac.replace(':', '')), args.channel)
        # Never over another profile, whose address the device may keep.
        with open(os.open(args.output, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), 'wb') as output:
            output.write(data)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(f'{args.output}: a profile for the address {args.mac}')


if __name__ == '__main__':
    main()
