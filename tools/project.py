#!/usr/bin/env python3
"""Small command interface for building, launching and packaging SOS2."""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import arch
from host_tools import create_if_missing

ROOT = Path(__file__).resolve().parents[1]

HELP = """SOS2 (README.md)
  make            the QEMU kernel for ARCH and the storage tools
  make fetch      download the engine's pinned sources and the Adreno firmware
  make sdk-fetch  download the C SDK's pinned sources
  make sdk        prepare the native C SDK for ARCH
  make apps       build SDK packages and build/apps-<arch>/index.txt (APP=id for just one)
  make engine     build the system bundle with WebKit, Updater and Filer
  make run        start SOS2 in QEMU
  make redmi2     the Redmi 2's boot image and installed system (STORAGE=ram)
  make nexus5     the Nexus 5's RAM boot image, installed system
  make gta7lite   the Galaxy Tab A7 Lite's images and installed system
  make x64        the PC's SATA partition image, EFI loader and update
  make build/host/install-pc   Linux helper for a prepared SATA partition
  make x86        the 32-bit system for v86 (copy.sh/v86): bzImage, initrd,
                  data disk
  make x64-run    boot make x64's files on a disposable QEMU SATA disk
  make test-pc-wifi   test the radio and Wi-Fi details screen with synthetic data
  make x86-run    start make x86's bzImage and initrd on QEMU's BIOS PC
  make publish    push the built devices' releases to GitHub Pages
  make publish-apps  build and publish the ARCH catalog (APP=id updates one published app)
  make wpt-fetch  download the pinned web-platform-tests (about 130 MB)
  make wpt        run them in QEMU against the baseline (docs/wpt.md)
  make clean      delete build/, downloads and disks included

Device targets never touch the device, and set ARCH themselves: redmi2 and
nexus5 arm32, gta7lite arm64, x64 and x86 their own.

  ARCH=arm32      QEMU's system: arm32 (default), arm64 or x64 (x86: make x86-run)
  STORAGE=ram     run, redmi2, x86-run: persistent keeps data
  DISK_MIB=N      new QEMU disks: 4096 MiB by default, 194 MiB on x86
  ENGINE=path     the engine bundle; run takes none for an empty desktop
  JOBS=8          parallel jobs for make engine
  RUN_ARGS='...'  run, x64-run, x86-run: tools/run_qemu.py --help,
                  such as --cpus 1, --accel tcg, --screen 1920x1200,
                  --jsc useJIT=false, --audio none
  PUBLISH=x64     publish only these: redmi2, gta7lite, nexus5, x64, x86
  WPT_ARCH, WPT_PATHS, WPT_JOBS, WPT_UPDATE=1: docs/wpt.md

Device options, with their defaults in the Makefile:
  REDMI2_WIFI_FIRMWARE, NEXUS5_WIFI_FIRMWARE, GTA7LITE_WIFI_FIRMWARE: Wi-Fi
  firmware folders; REDMI2_ADRENO_FIRMWARE, NEXUS5_ADRENO_FIRMWARE: GPU
  firmware from make fetch; GTA7LITE_STOCK: the tablet's stock images;
  GTA7LITE_TOUCH_FIRMWARE: its touch firmware; *_WIFI_PROFILE=file: a network
  joined at boot (make publish refuses it); *_JSC: JavaScriptCore options for pages.
  docs/redmi2.md, docs/nexus5.md and docs/gta7lite.md have the details.
"""


def run(*args):
    subprocess.run([str(x) for x in args], cwd=ROOT, check=True)


def clean():
    # Everything under build/ is regenerated or re-fetched: tracked firmware
    # lives in third_party/, and `make fetch` restores downloads.
    build = ROOT / 'build'
    if build.is_symlink() or build.is_file():
        build.unlink()
    elif build.is_dir():
        shutil.rmtree(build)
    print('Removed build/; run make fetch and make engine to rebuild the engine.')


def launch(engine, storage, extra):
    args = [sys.executable, ROOT / 'tools/run_qemu.py', '--arch', arch.ARCH]
    if storage == 'ram':
        args += ['--ram-only']
    else:
        disk = ROOT / f'build/native-{arch.ARCH}/userdata.img'
        mib = os.environ.get('DISK_MIB', '4096')
        create_if_missing(disk, lambda pending: run(ROOT / 'build/host/mkfs', '--userdata', pending, mib))
        args += ['--disk', disk]
    if engine:
        catalog = ROOT/'build'/('apps-'+arch.ARCH)
        selected = os.environ.get('APP')
        default_engine = ROOT/f'build/native-webkit-{arch.ARCH}/native-web.bundle'
        if storage == 'ram' and (selected or (engine == default_engine and (catalog/'index.txt').is_file())):
            from app_package import ram_preview
            with tempfile.TemporaryDirectory(prefix='sos2-preview-') as directory:
                preview = ram_preview(engine, catalog, selected, Path(directory)/'preview.bundle', arch.ARCH)
                run(*args, '--bundle', preview, *extra)
            return
        args += ['--bundle', engine]
    run(*args, *extra)


def check_engine(engine):
    """Check the bundle's packer and system program source stamp from make engine."""
    import system_programs
    stamp = engine.with_name(engine.name + system_programs.SOURCES_SUFFIX)
    if not stamp.is_file():
        return f'{engine.name} has no record of its programs\' sources; run make engine'
    if stamp.read_text().strip() != system_programs.signature():
        return f'{engine.name} was built with a different resource packer or system program sources; run make engine'
    return None


def release_name():
    """The build's name for the updater: UTC time and commit, with + when
    the checkout has uncommitted changes."""
    stamp = datetime.now(timezone.utc).strftime('%Y-%m-%d %H:%M')
    try:
        def git(*args):
            # No optional locks: status must not rewrite the index.
            return subprocess.run(['git', '--no-optional-locks', *args], cwd=ROOT, check=True,
                                  capture_output=True, text=True).stdout.strip()
        commit = git('rev-parse', '--short=7', 'HEAD')
        changed = git('status', '--porcelain', '--untracked-files=no')
    except (OSError, subprocess.CalledProcessError):
        return stamp
    return f"{stamp} {commit}{'+' if changed else ''}"


def redmi2(engine, storage):
    output = ROOT / ('build/redmi2-browser-ram/boot.img' if storage == 'ram'
                     else 'build/redmi2-browser/boot.img')
    args = [sys.executable, ROOT / 'tools/package_redmi2.py',
            '--kernel', ROOT / 'build/redmi2-protected-arm32/kernel.img',
            '--elf', ROOT / 'build/redmi2-protected-arm32/kernel.elf',
            '--dtb', ROOT / 'build/redmi2/boot.dtb',
            '--resources', engine, '--output', output, '--release', release_name()]
    if storage == 'ram':
        # The installed system shares the RAM image's compressed resources.
        args += ['--ram-only', '--install-dir', ROOT / 'build/redmi2-install']
    for variable, option in (('REDMI2_WIFI_FIRMWARE', '--wifi-firmware-dir'),
                             ('REDMI2_ADRENO_FIRMWARE', '--adreno-firmware-dir'),
                             ('REDMI2_WIFI_PROFILE', '--wifi-profile'),
                             ('REDMI2_JSC', '--jsc')):
        if os.environ.get(variable):
            args += [option, os.environ[variable]]
    run(*args)


def gta7lite(engine):
    args = [sys.executable, ROOT / 'tools/package_gta7lite.py',
            '--kernel', ROOT / 'build/gta7lite-arm64/kernel.img', '--resources', engine,
            '--release', release_name(), '--output-dir', ROOT / 'build/gta7lite']
    if os.environ.get('GTA7LITE_STOCK'):
        # The installed system for make publish, beside the flash images.
        args += ['--stock', os.environ['GTA7LITE_STOCK'], '--install-dir', ROOT / 'build/gta7lite-install']
    touch = os.environ.get('GTA7LITE_TOUCH_FIRMWARE')
    if touch and Path(touch).is_dir():
        args += ['--touch-firmware', touch]
    elif touch:
        print(f'GTA7LITE_TOUCH_FIRMWARE: no folder {touch}, so no touch')
    wifi = os.environ.get('GTA7LITE_WIFI_FIRMWARE')
    if wifi and Path(wifi).is_dir():
        args += ['--wifi-firmware', wifi]
    elif wifi:
        print(f'GTA7LITE_WIFI_FIRMWARE: no folder {wifi}, so no Wi-Fi')
    if os.environ.get('GTA7LITE_WIFI_PROFILE'):
        args += ['--wifi-profile', os.environ['GTA7LITE_WIFI_PROFILE']]
    if os.environ.get('GTA7LITE_JSC'):
        args += ['--jsc', os.environ['GTA7LITE_JSC']]
    run(*args)


def x64(engine):
    """Package the installed SATA system and its matching update."""
    run(sys.executable, ROOT / 'tools/package_pc.py',
        '--kernel', ROOT / 'build/pc-x64/kernel.elf', '--loader', ROOT / 'build/pc-x64/SOS2X64.EFI',
        '--resources', engine, '--release', release_name(),
        '--output-dir', ROOT / 'build/x64', '--install-dir', ROOT / 'build/x64-install')


def x64_run(extra):
    from package_pc import LOADER, PARTITION
    from pc_disk import MIB, sata_regions, write_disk

    images = ROOT / 'build/x64'
    if not all((images / name).is_file() for name in (LOADER, PARTITION)):
        raise OSError('missing SATA image or EFI loader. Run make x64 first')
    size = int(os.environ.get('DISK_MIB', '4096')) * MIB
    with tempfile.TemporaryDirectory(prefix='sos2-q35-') as directory:
        disk = Path(directory) / 'sata.img'
        write_disk(disk, sata_regions((images / LOADER).read_bytes(),
                                      (images / PARTITION).read_bytes(), size), size)
        run(sys.executable, ROOT / 'tools/run_qemu.py', '--machine', 'pc', '--disk', disk, *extra)


def x86(engine):
    """The x86 system for v86 as a bzImage, an initrd and an empty data disk
    (tools/package_v86.py), and beside them the release for make publish."""
    run(sys.executable, ROOT / 'tools/package_v86.py', '--kernel', ROOT / 'build/pc-x86/kernel.elf',
        '--setup', ROOT / 'build/pc-x86/linux-boot.bin', '--resources', engine, '--release', release_name(),
        '--disk-mib', os.environ.get('DISK_MIB', '194'),
        '--output-dir', ROOT / 'build/x86', '--install-dir', ROOT / 'build/x86-install')


def x86_run(storage, extra):
    """make x86's files on QEMU's BIOS PC; STORAGE=persistent adds a data
    disk kept between runs, build/x86-run/userdata.img, first a copy of the empty
    one."""
    kernel, initrd = ROOT / 'build/x86/sos2-x86.bzimage', ROOT / 'build/x86/sos2-x86.initrd'
    empty = ROOT / 'build/x86/sos2-x86-data.img'
    if not kernel.is_file() or not initrd.is_file() or not empty.is_file():
        raise OSError('no bzImage, initrd and data disk yet; run make x86')
    disk = []
    if storage == 'persistent':
        kept = ROOT / 'build/x86-run/userdata.img'
        create_if_missing(kept, lambda pending: run('cp', '--sparse=always', empty, pending))
        disk = ['--disk', kept]
    run(sys.executable, ROOT / 'tools/run_qemu.py', '--machine', 'bios', '--kernel', kernel, '--bundle', initrd,
        *disk, *extra)


def nexus5(engine):
    args = [sys.executable, ROOT / 'tools/package_nexus5.py',
            '--kernel', ROOT / 'build/nexus5-arm32/kernel.img',
            '--elf', ROOT / 'build/nexus5-arm32/kernel.elf',
            '--dtb', ROOT / 'build/nexus5/boot.dtb',
            '--resources', engine, '--release', release_name(), '--output-dir', ROOT / 'build/nexus5',
            '--install-dir', ROOT / 'build/nexus5-install']
    if os.environ.get('NEXUS5_JSC'):
        args += ['--jsc', os.environ['NEXUS5_JSC']]
    adreno = os.environ.get('NEXUS5_ADRENO_FIRMWARE')
    if adreno and (ROOT / adreno).is_dir():
        args += ['--adreno-firmware-dir', ROOT / adreno]
    wifi = os.environ.get('NEXUS5_WIFI_FIRMWARE')
    if wifi and (ROOT / wifi).is_dir():
        args += ['--wifi-firmware', ROOT / wifi]
    elif wifi:
        print(f'NEXUS5_WIFI_FIRMWARE: no folder {wifi}, so Wi-Fi reads the firmware from Android\'s system partition')
    if os.environ.get('NEXUS5_WIFI_PROFILE'):
        args += ['--wifi-profile', os.environ['NEXUS5_WIFI_PROFILE']]
    run(*args)


# The Makefile's targets that run here. It sets the device targets' ARCH.
COMMANDS = ('help', 'clean', 'run', 'publish', 'redmi2', 'nexus5', 'gta7lite', 'x64', 'x86', 'x64-run',
            'x86-run')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=COMMANDS)
    parser.add_argument('--engine', default=f'build/native-webkit{arch.SUFFIX}/native-web.bundle')
    parser.add_argument('--storage', choices=('ram', 'persistent'), default='ram')
    argv = sys.argv[1:]
    split = argv.index('--') if '--' in argv else len(argv)
    args = parser.parse_args(argv[:split])
    extra = argv[split + 1:]
    command = args.command
    if extra and command not in ('run', 'x64-run', 'x86-run'):
        parser.error('only run, x64-run and x86-run take launcher options')
    if command == 'help':
        print(HELP, end='')
        return
    if command == 'clean':
        clean()
        return
    try:
        if command == 'x64-run':
            x64_run(extra)
            return
        if command == 'x86-run':
            x86_run(args.storage, extra)
            return
        if command == 'run' and arch.ARCH == 'x86':
            parser.error('x86 runs as v86 starts it: make x86, then make x86-run')
        if command == 'publish':
            devices = os.environ.get('PUBLISH', '').split()
            run(sys.executable, ROOT / 'tools/publish_pages.py', *(f'--device={d}' for d in devices))
            return
        engine = None if args.engine == 'none' else ROOT / args.engine
        if command != 'run' and engine is None:
            parser.error(f'{command} requires an engine bundle; run make engine first')
        if engine is not None and not engine.is_file():
            parser.error('engine bundle is missing; run make engine or set ENGINE to an existing bundle')
        stale = engine and check_engine(engine)
        if stale:
            parser.error(stale)
        if command == 'run':
            launch(engine, args.storage, extra)
        elif command == 'gta7lite':
            gta7lite(engine)
        elif command == 'nexus5':
            nexus5(engine)
        elif command == 'x64':
            x64(engine)
        elif command == 'x86':
            x86(engine)
        else:
            redmi2(engine, args.storage)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, str(error) + '\n')


if __name__ == '__main__':
    main()
