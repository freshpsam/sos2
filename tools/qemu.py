"""Run SOS2 in QEMU: on its ARM, AArch64 and x64 (microvm) machines, as make run does; with --pc on a
PC that UEFI starts from a SATA disk, as make x64-run does; or, for x86, on a BIOS PC like the v86
emulator's, as make x86-run does."""
import argparse
import functools
import inspect
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

from engine import bundle
from tools.host import ROOT, host_arch

# QEMU's program, a variable that names another, the CPU, unless the host's
# runs natively, and the most CPUs.
MACHINES = {'arm32': ('qemu-system-arm', 'QEMU_ARM32', 'cortex-a15', 4),
            'arm64': ('qemu-system-aarch64', 'QEMU_ARM64', 'cortex-a53', 8),
            'x64': ('qemu-system-x86_64', 'QEMU_X86_64', 'max', 8),
            'x86': ('qemu-system-i386', 'QEMU_I386', 'max', 8)}
MAC = platform.system() == 'Darwin'
DISPLAY = 'cocoa' if MAC else 'gtk'
SOUND = ('pa', 'pipewire', 'alsa', 'sdl', 'coreaudio')
# The services of kernel/remote, and where --remote puts them on this computer.
# FTP's data ports keep their numbers.
VNC, FTP, TELNET, FTP_DATA = 5900, 21, 23, range(40000, 40004)
REMOTE = {VNC: 5900, FTP: 2121, TELNET: 2323}


def path(value):
    """A file for QEMU's options, its commas doubled."""
    return str(Path(value).resolve()).replace(',', ',,')


def accelerator(arch, accel=None):
    """What runs arch: accel, or natively where this computer can, else emulation."""
    native = 'hvf' if arch == 'arm64' else 'kvm' if arch in ('x64', 'x86') else None
    if accel is None:
        usable = MAC if native == 'hvf' else native and os.access('/dev/kvm', os.R_OK | os.W_OK)
        return native if usable and host_arch() == ('arm64' if native == 'hvf' else 'x64') else 'tcg'
    if accel not in (native, 'tcg'):
        raise ValueError(f'--accel {accel} cannot run the {arch} system')
    return accel


def base(arch, cpus, accel, display):
    """What every machine's command line starts with."""
    program, variable, cpu, most = MACHINES[arch]
    if not 1 <= cpus <= most:
        raise ValueError(f'--cpus: 1-{most} on {arch}')
    accel = accelerator(arch, accel)
    # QEMU reports an invariant TSC's frequency (arch/x64/apic.c).
    cpu = {'kvm': 'host,+invtsc', 'hvf': 'host'}.get(accel, cpu)
    return [os.environ.get(variable, program), '-name', 'sos2', '-nodefaults', '-cpu', cpu, '-accel', accel,
            '-smp', str(cpus), '-m', '2G', '-display', display]


def network(card, ports=()):
    """A network card on QEMU's own network, with ports of this computer, for it alone, that lead to SOS2's."""
    forwards = [*ports, *((port, port) for port in FTP_DATA if any(guest == FTP for _, guest in ports))]
    options = ','.join(['user,id=network', *(f'hostfwd=tcp:127.0.0.1:{port}-:{guest}' for port, guest in forwards)])
    return ['-netdev', options, '-device', f'{card},netdev=network,mac=52:54:00:53:4f:53']


def default_audio(display):
    """With a window, PulseAudio's server, which PipeWire has too, else PipeWire's own: QEMU stops at the start
    without its server. Else no sound."""
    if display == 'none':
        return 'none'
    if MAC:
        return 'coreaudio'
    runtime = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}'))
    if os.environ.get('PULSE_SERVER') or (runtime/'pulse/native').exists():
        return 'pa'
    return 'pipewire' if (runtime/'pipewire-0').exists() else 'none'


def sound(audio, display, *devices):
    """The options for sound devices that play to audio, or none."""
    audio = audio or default_audio(display)
    if audio == 'none':
        return []
    backend, _, wav = audio.partition(':')
    if audio not in SOUND and not (backend == 'wav' and wav):
        raise ValueError(f"--audio: {', '.join(SOUND)}, wav:FILE or none")
    # At the guest's rate, so that QEMU does not resample.
    options = f'{backend},id=sound,out.frequency=48000' + (f',path={path(wav)}' if wav else '')
    return ['-audiodev', options, *(word for device in devices for word in ('-device', device))]


def screen_size(screen):
    """WIDTHxHEIGHT as two numbers; the shape sets the desktop's width (kernel/desktop/display.c)."""
    match = re.fullmatch(r'(\d{3,4})x(\d{3,4})', screen)
    if not match or not (320 <= int(match[1]) <= 7680 and 240 <= int(match[2]) <= 4320):
        raise ValueError('--screen: WIDTHxHEIGHT, such as 1280x720 or 1920x1200')
    return int(match[1]), int(match[2])


@functools.cache
def arm_machine(program):
    """virt-10.2, whose GICv2 is QEMU's own under HVF too, or an older QEMU's newest."""
    try:
        listed = subprocess.run([program, '-machine', 'help'], capture_output=True, text=True).stdout
    except OSError:
        return 'virt-10.2'
    return 'virt-10.2' if re.search(r'^virt-10\.2 ', listed, re.M) else 'virt'


def command(arch, bundle=None, disk=None, cpus=4, accel=None, display=DISPLAY, screen='1280x720', scale=None, jsc=None,
            audio=None, ports=(), machine=None, boot=()):
    """QEMU's own machines, with virtio's devices: the system bundle, a data disk or everything in RAM, and
    more sos2.* boot arguments."""
    if jsc and (len(jsc) > 127 or not all('!' <= c <= '~' for c in jsc)):
        raise ValueError('--jsc: at most 127 printable characters without spaces')
    if scale and not re.fullmatch(r'native|\d{1,4}(\.\d{1,3})?', scale):
        raise ValueError('--scale: native, or a number such as 1 or 1.5')
    # virtio-tablet's guest draws no cursor.
    line = base(arch, cpus, accel, display if display == 'none' else f'{display},show-cursor=on')
    if arch == 'x64':
        # Entered through the kernel's PVH note: ACPI's MADT for the CPUs, the
        # PIT and the CMOS clock, no 8259 and no serial port.
        line += ['-machine', 'microvm,acpi=on,rtc=on,pit=on,pic=off,isa-serial=off']
    else:
        line += ['-machine', f'{machine or arm_machine(line[0])},secure=off,virtualization=off,gic-version=2']
    width, height = screen_size(screen)
    line += ['-kernel', str(ROOT/f"build/kernel/qemu-{arch}/kernel.{'elf' if arch == 'x64' else 'img'}"),
             '-global', 'virtio-mmio.force-legacy=false', *network('virtio-net-device', ports),
             '-device', f'virtio-gpu-device,xres={width},yres={height},max_outputs=1',
             '-device', 'virtio-tablet-device', '-device', 'virtio-keyboard-device', '-device', 'virtio-rng-device',
             # One stream, an output: nothing records.
             *sound(audio, display, 'virtio-sound-device,audiodev=sound,streams=1')]
    if disk:
        line += ['-drive', f'if=none,id=disk,file={path(disk)},format=raw,cache=writeback',
                 '-device', 'virtio-blk-device,drive=disk']
    if bundle:
        line += ['-initrd', str(Path(bundle).resolve())]
    arguments = ([] if disk else ['sos2.storage=ram']) + [f'sos2.{name}={value}' for name, value in (
        ('scale', scale), ('jsc', jsc)) if value] + list(boot)
    return line + ['-append', ' '.join(arguments)]


# OVMF's code and variables, as distributions install them.
OVMF = (('/usr/share/OVMF/OVMF_CODE_4M.fd', '/usr/share/OVMF/OVMF_VARS_4M.fd'),
        ('/usr/share/edk2/x64/OVMF_CODE.4m.fd', '/usr/share/edk2/x64/OVMF_VARS.4m.fd'),
        ('/usr/share/edk2/ovmf/OVMF_CODE.fd', '/usr/share/edk2/ovmf/OVMF_VARS.fd'),
        ('/usr/share/OVMF/OVMF_CODE.fd', '/usr/share/OVMF/OVMF_VARS.fd'))


def pc_command(folder, disk=None, cpus=4, accel=None, display=DISPLAY, screen=None, audio=None, pointer='tablet',
               nic='e1000e', ports=()):
    """A PC with UEFI: QEMU's q35 with a SATA disk, by default one made of make x64's files in this
    temporary folder, a USB keyboard and pointer, Intel's network card and HD Audio."""
    chosen = (os.environ.get('OVMF_CODE'), os.environ.get('OVMF_VARS'))
    firmware = next((pair for pair in (chosen, *OVMF) if all(pair) and all(map(os.path.isfile, pair))), None)
    if not firmware:
        raise ValueError('--pc needs OVMF (the package ovmf or edk2-ovmf), or OVMF_CODE and OVMF_VARS')
    shutil.copyfile(firmware[1], folder/'variables')
    if not disk:
        from tools.disk import sata
        disk = folder/'sata.img'
        sata.write(disk, ROOT/'build/x64', int(os.environ.get('DISK_MIB') or 4096))
    vga = 'VGA'
    if screen:
        # QEMU cuts the width down to whole groups of eight pixels, but OVMF
        # goes on with the one it was told: offer a width both agree on.
        width, height = screen_size(screen)
        vga += f',xres={(width + 4) // 8 * 8},yres={height}'
    return [*base('x64', cpus, accel, display), '-machine', 'q35',
            '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={path(firmware[0])}',
            '-drive', f"if=pflash,format=raw,unit=1,file={path(folder/'variables')}",
            '-drive', f'if=none,id=disk,format=raw,file={path(disk)}',
            '-device', 'ide-hd,bus=ide.0,drive=disk,bootindex=0', '-device', vga, '-device', 'qemu-xhci,id=usb',
            '-device', 'usb-kbd,bus=usb.0', '-device', f'usb-{pointer},bus=usb.0', *network(nic, ports),
            *sound(audio, display, 'ich9-intel-hda', 'hda-output,audiodev=sound')]


# Where v86 puts a bzImage's initrd (its src/kernel.js), and where the image's
# header takes its address and size (boards/v86/linux_boot.S).
INITRD, INITRD_FIELDS = 64 << 20, 0x218


def bios_command(folder, disk=None, cpus=1, accel=None, display=DISPLAY, ports=()):
    """A PC like the v86 emulator's, started as v86 starts make x86's bzImage: QEMU's i440fx with
    SeaBIOS, the initrd where v86 puts it (QEMU would choose the top of RAM), Bochs's display, PS/2,
    an NE2000 and, if given, a data disk on the first IDE channel."""
    kernel, initrd = (ROOT/f'build/x86/sos2-x86.{part}' for part in ('bzimage', 'initrd'))
    if not (kernel.is_file() and initrd.is_file()):
        raise ValueError(f"{ROOT/'build/x86'} has no system; run make x86")
    image = bytearray(kernel.read_bytes())
    struct.pack_into('<II', image, INITRD_FIELDS, INITRD, initrd.stat().st_size)
    (folder/'bzimage').write_bytes(image)
    return [*base('x86', cpus, accel, display), '-machine', 'pc', '-vga', 'std', '-kernel', str(folder/'bzimage'),
            '-device', f'loader,file={path(initrd)},addr={INITRD:#x},force-raw=on', *network('ne2k_pci', ports),
            *(['-drive', f'file={path(disk)},if=ide,index=0,format=raw'] if disk else [])]


def main():
    parser = argparse.ArgumentParser(prog='python3 -m tools.qemu', description=__doc__)
    add = parser.add_argument
    add('--arch', choices=tuple(MACHINES), default=os.environ.get('SOS2_ARCH') or host_arch(),
        help="the system (default: SOS2_ARCH, else this computer's own)")
    add('--pc', action='store_true', help="x64: a PC that starts make x64's files from a disposable SATA disk, or "
        "from --disk")
    add('--bundle', type=Path, help="the engine's system.bundle; without one, an empty desktop")
    add('--disk', type=Path, help='a data disk that keeps files between runs; with --pc, a whole SATA disk')
    add('--cpus', type=int, help='1-4 on arm32, else 1-8 (default: 4; 1 on x86, as in v86)')
    add('--accel', choices=('kvm', 'hvf', 'tcg'), help='default: native where this computer can (KVM, or HVF on Apple '
        'silicon), else tcg, emulation')
    add('--display', choices=('gtk', 'sdl', 'cocoa', 'none'), help='the window, or none (default: cocoa on macOS, '
        'else gtk)')
    add('--screen', metavar='WIDTHxHEIGHT', help="the screen's size, whose shape sets the desktop's width (default: "
        "1280x720)")
    add('--scale', help="how many of the screen's pixels each of the desktop's takes, or native, the default: all "
        "there are")
    add('--audio', metavar='OUTPUT', help=f"{', '.join(SOUND)}, wav:FILE to record it, or none for no sound device "
        "(default: this computer's sound server, with a window)")
    add('--jsc', metavar='OPTIONS', help='JavaScriptCore options for pages, comma-separated, such as useJIT=false')
    add('--pointer', choices=('tablet', 'mouse'), help="with --pc: a pointer that follows the window's (the default), "
        "or a mouse")
    add('--nic', choices=('e1000e', 'igb'), help="with --pc: Intel's 82574L (the default), or the 82576, driven as the "
        "I225")
    add('--remote', action='store_true', help='reach VNC, FTP and Telnet from this computer, on the ports '
        + ', '.join(map(str, REMOTE.values())))
    services = {'remote': VNC, 'files': FTP, 'telnet': TELNET}
    for name, guest in services.items():
        add(f'--{name}-port', type=int, metavar='PORT',
            help=f'reach only that service, or on another port than {REMOTE[guest]}')
    given = {name: value for name, value in vars(parser.parse_args()).items() if value is not None}
    arch, pc, remote = (given.pop(name) for name in ('arch', 'pc', 'remote'))
    given['ports'] = [(port or REMOTE[guest], guest) for name, guest in services.items()
                      if (port := given.pop(f'{name}_port', None)) or remote]
    if pc and arch != 'x64':
        parser.error('--pc runs the x64 system')
    machine = pc_command if pc else bios_command if arch == 'x86' else command
    if other := given.keys() - inspect.signature(machine).parameters:
        parser.error(f"this machine takes no --{', --'.join(sorted(other))}")
    if 'disk' in given and not given['disk'].is_file():
        parser.error(f"--disk: no file {given['disk']}")
    with tempfile.TemporaryDirectory(prefix='sos2-qemu-') as folder:
        try:
            if 'bundle' in given:
                bundle.check(given['bundle'])
            line = machine(arch if machine is command else Path(folder), **given)
        except (OSError, RuntimeError, ValueError) as error:
            parser.error(str(error))
        if not shutil.which(line[0]):
            parser.error(f'{line[0]} is missing; install {MACHINES[arch][0]}')
        if machine is command and not Path(line[line.index('-kernel') + 1]).is_file():
            parser.error(f'the kernel is missing; run make ARCH={arch}')
        print('Starting SOS2 in QEMU. Close its window or press Ctrl-C to stop.', flush=True)
        signal.signal(signal.SIGINT, lambda *_: None)  # QEMU's too, which ends it
        sys.exit(subprocess.run(line).returncode)


if __name__ == '__main__':
    main()
