#!/usr/bin/env python3
"""Install the browser's local website on an existing native disk.

Every page shares the browser profile (/profiles/browser); its local website,
https://www.sos2.local/, is /data/www. Existing files are preserved unless
--replace is given. With --stick, the disk is a PC's stick image
(tools/package_pc.py) whose data volume SOS2 has formatted at its first
start: the volume in its sos2-data partition after the app store
(include/system_store.h).
"""
import argparse
import os
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parents[1]
TOOL=ROOT/'build/host/fs-image'
PROFILE='browser'


def install_files(disk,files,replace=False,stick=False):
    if not TOOL.is_file():raise RuntimeError('Build the disk editor with make build/host/fs-image')
    # Publish the entry document last. Each individual file is atomically renamed.
    operation = 'put' if replace else 'create'
    batch = bytearray()
    for name,source in sorted(files.items(),key=lambda item:(item[0]=='index.html',item[0])):
        path=Path(name)
        if path.is_absolute() or '..' in path.parts or '\\' in name:raise ValueError('Invalid site path: '+name)
        guest = '/www/' + name
        if stick:
            batch.extend(os.fsencode(guest) + b'\0' + os.fsencode(source) + b'\0')
        else:
            subprocess.run([TOOL, disk, PROFILE, operation, guest, source], check=True)
    if stick:
        subprocess.run([TOOL, '--stick', disk, PROFILE, operation], input=batch, check=True)


def site_files(directory):
    root=Path(directory);files={}
    if root.is_symlink():raise ValueError('Site imports must not contain symlinks: '+str(root))
    for path in sorted(root.rglob('*')):
        if path.is_symlink():raise ValueError('Site imports must not contain symlinks: '+str(path))
        if path.is_file():files[path.relative_to(root).as_posix()]=path
    if 'index.html' not in files:raise ValueError('Site requires index.html: '+str(root))
    return files


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('disk',type=Path)
    parser.add_argument('--site',type=Path,required=True,help='folder with index.html: the local website, https://www.sos2.local/')
    parser.add_argument('--replace',action='store_true',help='explicitly replace supplied files; unrelated files are preserved')
    parser.add_argument('--stick',action='store_true',help='the disk is a PC stick image whose data volume SOS2 formatted')
    args=parser.parse_args()
    try:
        install_files(args.disk,site_files(args.site),args.replace,args.stick)
    except (OSError,ValueError,RuntimeError,subprocess.CalledProcessError) as error:parser.exit(1,str(error)+'\n')
    print('Web content installed under /data/www; '+('selected files updated' if args.replace else 'existing files preserved'))


if __name__=='__main__':main()
