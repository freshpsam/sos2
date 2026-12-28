"""Try the phones' and the tablet's trial boots (kernel/boot/arm_trial.c) in QEMU, with RAM in place of
the eMMC: python3 -m tests.arm_trials [nexus5|redmi2|gta7lite ...].

Two small kernels (arm_trials.c), linked with the board's own boot code at its own address, start
each other: a trial that is kept, one that is rolled back and one whose write fails."""
import gzip
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from tools.host import ROOT
from tools.package import android, gta7lite, nexus5, redmi2, release
from tools.targets import TARGETS

# QEMU's machines with RAM where the board's kernel lies, and where the disk's
# contents go, outside the RAM that the loader is told of (arm_trials.c).
BOARDS = {'nexus5': ('midway', 0x10000000), 'redmi2': ('virt', 0x50000000), 'gta7lite': ('virt', 0x60000000)}
OBJECTS = ('boot/arguments', 'boot/arm_trial', 'boot/memory', 'libc/string', 'system/sha256', 'system/update')


def image(name, kernel, candidate):
    """A boot image; the one on trial has a ramdisk of another, unaligned length, and an argument."""
    size = 8193 if candidate else 4096
    ramdisk = struct.pack('<4I', 0x5a524f53, 3, 128, size - 128).ljust(size, b'A')  # SORZ
    command_line = b'sos2.storage=installed' + (b' sos2.test=1' if candidate else b'')
    tree = b'\xd0\x0d\xfe\xed'.ljust(5000, b'T')
    limit = TARGETS[name].boot_limit
    if name == 'gta7lite':
        return android.image(gzip.compress(kernel, 0, mtime=0), ramdisk, command_line + b' ' + gta7lite.BOOTOPT,
                             limit=limit, kernel_address=gta7lite.KERNEL_ADDRESS, ramdisk_address=0x51b00000,
                             second_address=0, tags_address=0, dtb=tree, dtb_address=0x50000000,
                             trailer=gta7lite.TRAILER)
    addresses = (nexus5 if name == 'nexus5' else redmi2).ADDRESSES
    return android.image(kernel + tree, ramdisk, command_line, limit=limit, **addresses)


def test(name, work):
    arch, (machine, disk) = TARGETS[name].arch, BOARDS[name]
    arm32, build = arch == 'arm32', ROOT/f'build/kernel/{name}'
    objects = [build/f'{path}.o' for path in ('arch/arm/boot_cache',
                                              *(f'arch/{arch}/{part}' for part in ('boot', 'boot_cache', 'cache_ops')),
                                              *(f'kernel/{part}' for part in OBJECTS))]
    subprocess.run(['make', '-s', *(path.relative_to(ROOT) for path in objects), f'build/kernel/{name}/kernel.ld'],
                   cwd=ROOT, check=True)
    prefix = os.environ.get(f'{arch.upper()}_PREFIX', 'arm-none-eabi-' if arm32 else
                            str(ROOT/'build/system-tools/aarch64-none-elf/bin/aarch64-none-elf-'))
    cpu = 'cortex-a15' if arm32 else 'cortex-a53'
    compiler = [f'{prefix}gcc', '-O2', '-ffreestanding', '-nostdlib', '-fno-builtin', '-fno-pic', '-fno-pie',
                '-fno-stack-protector', '-mgeneral-regs-only', '-iquote', 'kernel', '-iquote', 'arch', '-iquote',
                'boards', '-iquote', 'sdk', '-Isdk/include', f'-Iarch/{arch}/include', '-DSOS2_DEVICE=1',
                f'-DSOS2_BOARD_{name.upper()}=1',
                f'-DSYSTEM_BOOT_LIMIT={TARGETS[name].boot_limit}', f'-DTEST_DISK={disk}',
                *(['-DSOS2_PHONE=1', '-marm', f'-mcpu={cpu}', '-mno-unaligned-access', '-mfloat-abi=soft'] if arm32 else
                  ['-mstrict-align', '-no-pie']),
                '-Wl,--build-id=none,-z,noexecstack', '-T', build/'kernel.ld', 'tests/arm_trials.c', *objects, '-lgcc']

    def build_image(kernel, *flags):
        subprocess.run([*compiler, *flags, '-o', work/f'{kernel}.elf'], cwd=ROOT, check=True)
        subprocess.run([f'{prefix}objcopy', '-O', 'binary', work/f'{kernel}.elf', work/'raw'], check=True)
        return image(name, (work/'raw').read_bytes(), kernel == 'candidate')

    (work/'installed').write_bytes(build_image('installed'))
    for mode in ('keep', 'rollback', 'failed_write'):
        print(name, mode, flush=True)
        candidate = build_image('candidate', '-DCANDIDATE', f'-D{mode.upper()}')
        (work/'update').write_bytes(release.update(name, 'test', candidate))
        subprocess.run([f"qemu-system-{'arm' if arm32 else 'aarch64'}", '-machine', machine, '-cpu', cpu,
                        '-m', '2048M' if arm32 else '1024M', '-display', 'none', '-nodefaults', '-semihosting',
                        *(['-device', f'loader,file={work}/installed.elf,cpu-num=0'] if arm32 else
                          ['-kernel', work/'installed.elf']),
                        '-device', f'loader,file={work}/installed,addr={disk:#x},force-raw=on',
                        '-device', f'loader,file={work}/update,addr={disk + (64 << 20):#x},force-raw=on'],
                       check=True, timeout=20)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder:
        for board in sys.argv[1:] or BOARDS:
            test(board, Path(folder))
