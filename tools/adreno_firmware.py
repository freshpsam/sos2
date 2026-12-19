#!/usr/bin/env python3
"""Fetch explicitly or validate the pinned, unmodified Adreno firmware pairs:
the Redmi 2's A306 (a300_*) and the Nexus 5's A330 (a330_*), each with
linux-firmware's redistribution notices."""
import argparse
import hashlib
import os
from pathlib import Path
import tempfile
from urllib.request import urlopen

REVISION = '69e51bb26f3fa3e118dd770f1962a93bed690dc1'
BASE = 'https://gitlab.com/kernel-firmware/linux-firmware/-/raw/'+REVISION+'/'
FILES = {
    'a300_pm4.fw': ('qcom/a300_pm4.fw', 9220, 'f78c57e879e96a2c0ceeea31dbd30f7f1d4526f9c876e80481c654f08daaecd3'),
    'a300_pfp.fw': ('qcom/a300_pfp.fw', 1156, 'b6e66400d46d52dc343d370b94362d564a765994bda47dc026961dd47a9ca7a9'),
    'LICENSE.qcom.txt': ('LICENSES/LICENSE.qcom', 13962, 'be904cd28cb292b80cdb6cf412ab0d9159d431671e987ad433c1f62e0988a9bc'),
    'NOTICE.txt': ('LICENSES/NOTICE.qcom', 23966, 'fa43e1b9a13b341a07adca9dbe73d0f9072d7966fdfe811c01f0dd2872d7309a'),
}
A330_FILES = {
    'a330_pm4.fw': ('qcom/a330_pm4.fw', 9220, '2057bff39ad2ab0b4d4ad755c52bf9d0c139293aa823bde992094ce27304b000'),
    'a330_pfp.fw': ('qcom/a330_pfp.fw', 2212, 'e4ee76b287961f56e6a606ed5baf7127d9fd9a0d421b516af32fa655f1fdb5de'),
    'LICENSE.qcom.txt': FILES['LICENSE.qcom.txt'],
    'NOTICE.txt': FILES['NOTICE.txt'],
}
GPUS = {'a306': FILES, 'a330': A330_FILES}


def validate(name, data, files=FILES):
    _, size, digest = files[name]
    if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError('Adreno '+name+' does not match the pinned firmware/notice')
    return data


def resources(directory, files=FILES):
    return {('/firmware/adreno/'+name).encode(): validate(name, (directory/name).read_bytes(), files)
            for name in files}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('fetch',))
    parser.add_argument('directory', type=Path)
    parser.add_argument('--gpu', choices=sorted(GPUS), default='a306')
    args = parser.parse_args()
    files = GPUS[args.gpu]
    # Fetch/validate all bytes before publishing. Never replace an existing
    # mismatching backup. Packaging itself never downloads anything.
    data = {}
    for name, (path, _, _) in files.items():
        target = args.directory/name
        content = target.read_bytes() if target.exists() else urlopen(BASE+path, timeout=30).read()
        data[name] = validate(name, content, files)
    args.directory.mkdir(parents=True, exist_ok=True)
    for name, content in data.items():
        target = args.directory/name
        if not target.exists():
            fd, partial_name = tempfile.mkstemp(prefix='.' + name + '-', dir=args.directory)
            partial = Path(partial_name)
            try:
                with os.fdopen(fd, 'wb') as f:
                    os.fchmod(f.fileno(), 0o644)
                    f.write(content)
                partial.replace(target)
            except BaseException:
                partial.unlink(missing_ok=True)
                raise
    resources(args.directory, files)
    print('Verified pinned '+args.gpu.upper()+' firmware and redistribution notices')


if __name__ == '__main__':
    main()
