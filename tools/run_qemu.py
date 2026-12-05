#!/usr/bin/env python3
"""Launch SOS2 in QEMU with optional writable storage: QEMU's ARM machine, its
AArch64 one with --arch arm64, or its x64 microvm with --arch x64; or, with
--machine pc, a PC (q35 with OVMF's UEFI) started from the USB stick that
make x64 builds; or, with --machine bios, the 32-bit system on a BIOS-era PC
as the v86 emulator has one, started from the bzImage and initrd that make
x86 builds."""
import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import tempfile
from host_tools import create_if_missing

ROOT = Path(__file__).resolve().parents[1]

# Per architecture: QEMU binary (and its override variable), CPU, CPU limit,
# RAM (the arm32 page pool, 640 MiB, about the Redmi 2's, is fixed in
# arch/arm32/resources.ld; arm64's spans the free stretches the DTB reports).
MACHINES = {"arm32": ("QEMU_ARM32", "qemu-system-arm", "cortex-a15", 4, "2G"),
            "arm64": ("QEMU_ARM64", "qemu-system-aarch64", "cortex-a53", 8, "2G"),
            # The CPU follows the accelerator (x86_cpu).
            "x64": ("QEMU_X86_64", "qemu-system-x86_64", None, 8, "2G")}
AUDIO = ("pa", "pipewire", "alsa", "sdl")

def default_audio(display):
    """With a window, PulseAudio's server, which PipeWire also provides, else
    PipeWire's own: QEMU stops at start when its server is missing. Without a
    window or either server, no sound device."""
    if display not in ("gtk", "sdl"):
        return "none"
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    if os.environ.get("PULSE_SERVER") or (runtime / "pulse/native").exists():
        return "pa"
    return "pipewire" if (runtime / "pipewire-0").exists() else "none"

def kvm_usable():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)

def path(value):
    """A file for QEMU's options, its commas doubled."""
    return str(Path(value).resolve()).replace(",", ",,")

def x86_cpu(accel):
    """KVM's host CPU with an invariant TSC, whose frequency QEMU then reports
    (arch/x64/apic.c); TCG's most capable model."""
    return "host,+invtsc" if accel == "kvm" else "max"

# OVMF's code and variable store, as distributions install them; OVMF_CODE
# and OVMF_VARS name others.
OVMF = (("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),
        ("/usr/share/edk2/x64/OVMF_CODE.4m.fd", "/usr/share/edk2/x64/OVMF_VARS.4m.fd"),
        ("/usr/share/edk2/ovmf/OVMF_CODE.fd", "/usr/share/edk2/ovmf/OVMF_VARS.fd"),
        ("/usr/share/OVMF/OVMF_CODE.fd", "/usr/share/OVMF/OVMF_VARS.fd"))

def ovmf():
    if os.environ.get("OVMF_CODE") and os.environ.get("OVMF_VARS"):
        return Path(os.environ["OVMF_CODE"]), Path(os.environ["OVMF_VARS"])
    for code, variables in OVMF:
        if Path(code).is_file() and Path(variables).is_file():
            return Path(code), Path(variables)
    raise ValueError("--machine pc needs OVMF (the ovmf or edk2-ovmf package), or OVMF_CODE and OVMF_VARS")

def kernel_numbers(header, prefix):
    """The numbers an SOS2 header names prefix_NAME = number, by NAME."""
    text = (ROOT / "include" / header).read_text()
    return {name: int(number) for name, number in re.findall(rf"\b{prefix}_(\w+) = (\d+)", text)}

# The remote desktop's VNC port and the file server's FTP ports in SOS2, and
# the ports of this computer that reach the two with --remote.
REMOTE_DESKTOP = kernel_numbers("remote_desktop.h", "REMOTE_DESKTOP")
FILE_SERVER = kernel_numbers("file_server.h", "FILE_SERVER")
FILE_SERVER_DATA_PORTS = range(FILE_SERVER["DATA_PORT"], FILE_SERVER["DATA_PORT"] + FILE_SERVER["SESSIONS"])
REMOTE_PORT = REMOTE_DESKTOP["PORT"]
FILES_PORT = 2121

def network(remote=None, remote_port=None, files_port=None):
    """QEMU's user network; remote_port: that port of this computer, for this
    computer alone, reaches SOS2's remote desktop; files_port likewise its
    file server, whose data ports the same ports of this computer reach. With
    remote, a boot password, they are REMOTE_PORT and FILES_PORT unless
    given."""
    if remote is not None:
        remote_port = REMOTE_PORT if remote_port is None else remote_port
        files_port = FILES_PORT if files_port is None else files_port
    for option, port in (("--remote-port", remote_port), ("--files-port", files_port)):
        if port is not None and not 1024 <= port <= 65535:
            raise ValueError(f"{option}: 1024-65535")
    forward = f",hostfwd=tcp:127.0.0.1:{remote_port}-:{REMOTE_DESKTOP['PORT']}" if remote_port else ""
    if files_port:
        forward += f",hostfwd=tcp:127.0.0.1:{files_port}-:{FILE_SERVER['PORT']}" + \
            "".join(f",hostfwd=tcp:127.0.0.1:{port}-:{port}" for port in FILE_SERVER_DATA_PORTS)
    return "user,id=sos2net" + forward

def remote_password(remote):
    """--remote's password, as the kernel takes it
    (kernel/net/remote_desktop.c); VNC passwords end at eight characters."""
    if not (1 <= len(remote) <= 8 and all('!' <= c <= '~' for c in remote)):
        raise ValueError('--remote: a password of 1-8 printable ASCII characters')
    return remote

def screen_size(screen):
    """WIDTHxHEIGHT as two numbers: a screen's shape sets the desktop's width
    (kernel/display.c)."""
    width, _, height = screen.partition("x")
    if not (width.isdigit() and height.isdigit() and 320 <= int(width) <= 7680
            and 240 <= int(height) <= 4320):
        raise ValueError("--screen: WIDTHxHEIGHT, such as 1280x720 or 1920x1200")
    return int(width), int(height)

def pc_command(stick, display="gtk", cpus=4, audio=None, accel=None, pointer="tablet", screen=None,
               nic="e1000e", remote_port=None, files_port=None):
    """A PC: q35 with OVMF, whose writable variable store sits beside the
    stick; std VGA, whose GOP framebuffer is the screen (screen: the mode
    it offers OVMF first); the stick, a USB keyboard and a USB tablet or
    mouse on xHCI; an Intel network card (e1000e, the 82574L, or igb, the
    82576, whose registers Intel's I225 keeps) and HD Audio."""
    if nic not in ("e1000e", "igb"):
        raise ValueError("--nic: e1000e or igb")
    accel = accel or ("kvm" if kvm_usable() else "tcg")
    if not 1 <= cpus <= MACHINES["x64"][3]:
        raise ValueError(f"CPU count must be between 1 and {MACHINES['x64'][3]}")
    code, template = ovmf()
    variables = Path(stick).resolve().with_name("ovmf-vars.fd")
    create_if_missing(variables, lambda pending: shutil.copyfile(template, pending))
    audio = audio or default_audio(display)
    backend, _, wav = audio.partition(":")
    if not (audio == "none" or audio in AUDIO or (backend == "wav" and wav)):
        raise ValueError(f"--audio: {', '.join(AUDIO)}, wav:FILE or none")
    cmd = [os.environ.get("QEMU_X86_64", "qemu-system-x86_64"), "-name", "sos2", "-machine", "q35",
           "-cpu", x86_cpu(accel), "-accel", accel, "-smp", str(cpus), "-m", "2G", "-nodefaults",
           "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={path(code)}",
           "-drive", f"if=pflash,format=raw,unit=1,file={path(variables)}",
           "-display", display, "-serial", "none", "-monitor", "none",
           "-device", "VGA" + (",xres=%d,yres=%d" % screen_size(screen) if screen else ""),
           "-device", "qemu-xhci,id=xhci",
           "-drive", f"if=none,id=stick,format=raw,file={path(stick)}",
           "-device", "usb-storage,bus=xhci.0,drive=stick,bootindex=0",
           "-device", "usb-kbd,bus=xhci.0", "-device", f"usb-{pointer},bus=xhci.0",
           "-netdev", network(None, remote_port, files_port), "-device", f"{nic},netdev=sos2net,mac=52:54:00:53:4f:53"]
    if audio != "none":
        options = f"{backend},id=sos2audio,out.frequency=48000"
        if wav:
            options += ",path=" + path(wav)
        cmd += ["-audiodev", options, "-device", "ich9-intel-hda", "-device", "hda-output,audiodev=sos2audio"]
    return cmd

# Where v86 puts a bzImage's initrd (its src/kernel.js), and where the
# bzImage's header says it lies: that is, the header's ramdisk_image and
# ramdisk_size (arch/x86/linux_boot.S).
V86_INITRD = 64 << 20
RAMDISK_FIELDS = 0x218

def bios_command(kernel, initrd, display="gtk", cpus=1, accel=None, disk=None, remote=None,
                 remote_port=None, files_port=None, *, kernel_copy):
    """A BIOS-era PC as v86 emulates one, started as v86 starts a bzImage:
    QEMU's i440fx PC, whose SeaBIOS runs the bzImage's real-mode setup; the
    initrd at 64 MiB, where v86 puts it (QEMU's own choice would be the top of
    RAM), through a private copy of the bzImage whose header already names
    it; std VGA, whose Bochs mode the kernel sets; the PS/2 keyboard and
    mouse; an NE2000; one CPU, as v86 has, unless more are asked for; 2 GiB,
    all the kernel maps; and disk, a data disk (make x86's sos2-x86-data.img
    or a copy), as the primary IDE channel's first disk, where v86 puts its
    hard disk image. remote: an optional boot password for the remote
    desktop, added to that copy's command line (tools/package_v86.py wrote
    it into the bzImage, as v86 gives none), and reached at remote_port (5900
    unless given), the file server at files_port (2121 unless given)."""
    accel = accel or ("kvm" if kvm_usable() else "tcg")
    if not 1 <= cpus <= 8:
        raise ValueError("CPU count must be between 1 and 8")
    image = bytearray(Path(kernel).read_bytes())
    struct.pack_into("<II", image, RAMDISK_FIELDS, V86_INITRD, Path(initrd).stat().st_size)
    if remote is not None:
        from package_v86 import BOOT_INFO_COMMAND_LINE, BOOT_INFO_MAGIC, COMMAND_LINE_MAX
        at = image.find(BOOT_INFO_MAGIC) + BOOT_INFO_COMMAND_LINE
        line = bytes(image[at:at + COMMAND_LINE_MAX]).split(b"\0")[0] + \
            f" sos2.remote={remote_password(remote)}".encode()
        if at < BOOT_INFO_COMMAND_LINE or len(line) >= COMMAND_LINE_MAX:
            raise ValueError("--remote: --kernel has no command line with room for it; run make x86")
        image[at:at + len(line)] = line
    kernel_copy.write(image)
    kernel_copy.flush()
    kernel_path = f"/proc/self/fd/{kernel_copy.fileno()}"
    return [os.environ.get("QEMU_I386", "qemu-system-i386"), "-name", "sos2", "-machine", "pc",
            "-cpu", x86_cpu(accel), "-accel", accel, "-smp", str(cpus), "-m", "2G", "-nodefaults",
            "-vga", "std", "-display", display, "-serial", "none", "-monitor", "none",
            "-kernel", kernel_path, "-device", f"loader,file={path(initrd)},addr={V86_INITRD:#x},force-raw=on",
            "-netdev", network(remote, remote_port, files_port), "-device", "ne2k_pci,netdev=sos2net,mac=52:54:00:53:4f:53"] + \
        (["-drive", f"file={path(disk)},if=ide,index=0,format=raw"] if disk else [])

def command(display="gtk", bundle=None, disk=None, ram_only=False, cpus=4, graphics=None, arch="arm32",
            jsc=None, audio=None, accel=None, screen=None, boot=(), remote=None, remote_port=None,
            files_port=None):
    """QEMU's command line; graphics: the machine's own display (virtio-gpu on
    microvm, ramfb elsewhere) unless given; boot: more sos2.* boot arguments,
    such as sos2.open= (tools/wpt.py); remote supplies a boot password for
    the remote desktop and forwards remote_port (5900 unless given) and the
    file server's files_port (2121 unless given)."""
    variable, binary, cpu, limit, memory = MACHINES[arch]
    x64 = arch == "x64"
    graphics = graphics or ("virtio-gpu" if x64 else "ramfb")
    if screen and graphics == "ramfb":
        raise ValueError("--screen: ramfb's desktop is always 16:9; use --graphics virtio-gpu or virgl")
    accel = accel or ("kvm" if x64 and kvm_usable() else "tcg")
    if accel == "kvm" and not x64:
        raise ValueError("--accel kvm runs only the x64 system on this x86 host")
    if x64 and graphics == "ramfb":
        raise ValueError("--graphics: QEMU's microvm has no ramfb; use virtio-gpu or virgl")
    if not 1 <= cpus <= limit:
        raise ValueError(f'CPU count must be between 1 and {limit}')
    # As the phone checks them (tools/package_redmi2.py): the kernel takes up
    # to 127 bytes and stops at boot on more.
    if jsc is not None and (not jsc or len(jsc) > 127 or not all('!' <= c <= '~' for c in jsc)):
        raise ValueError('--jsc: 1-127 printable ASCII characters, comma-separated JavaScriptCore options')
    audio = audio or default_audio(display)
    backend, _, wav = audio.partition(":")
    if not (audio == "none" or audio in AUDIO or (backend == "wav" and wav)):
        raise ValueError(f"--audio: {', '.join(AUDIO)}, wav:FILE or none")
    if graphics == 'virgl' and display in ('gtk', 'sdl'):
        display += ',gl=on'
    if x64:
        # QEMU's microvm, booted through the kernel's PVH note: virtio-mmio
        # devices as on the ARM machines, ACPI's MADT for the CPUs, the PIT
        # and the CMOS clock; no 8259 and no serial port.
        machine = ["-machine", "microvm,acpi=on,rtc=on,pit=on,pic=off,isa-serial=off",
                   "-cpu", x86_cpu(accel), "-accel", accel]
        kernel = ROOT / f'build/resources-{arch}/kernel.elf'
    else:
        machine = ["-machine", "virt-10.2,secure=off,virtualization=off,gic-version=2", "-cpu", cpu, "-accel", "tcg"]
        kernel = ROOT / f'build/resources-{arch}/kernel.img'
    cmd = [os.environ.get(variable, binary),
           "-name", "sos2", *machine, "-smp", str(cpus), "-m", memory,
           "-kernel", str(kernel),
           "-display", display, "-serial", "none", "-monitor", "none",
           "-nic", "none", "-global", "virtio-mmio.force-legacy=false",
           "-netdev",network(remote, remote_port, files_port),"-device","virtio-net-device,netdev=sos2net,id=sos2net,mac=52:54:00:53:4f:53"]
    if graphics in ('virtio-gpu', 'virgl'):
        device = 'virtio-gpu-gl-device' if graphics == 'virgl' else 'virtio-gpu-device'
        width, height = screen_size(screen or "1280x720")
        cmd += ["-device", device+f",id=sos2gpu,xres={width},yres={height},max_outputs=1"]
    if not x64:
        cmd += ["-device", "ramfb,id=sos2ramfb"]
    cmd += ["-device", "virtio-tablet-device", "-device", "virtio-keyboard-device"]
    if disk:
        cmd += ["-drive",f"if=none,id=sos2disk,file={path(disk)},format=raw,cache=writeback",
                "-device","virtio-blk-device,drive=sos2disk"]
    if bundle:
        if arch in ('arm64', 'x64'):
            # As an Android boot image's ramdisk: the DTB (or x64's PVH start
            # information) says where it lies, and a compressed (SORZ) bundle
            # expands at boot.
            cmd += ["-initrd", str(Path(bundle).resolve())]
        else:
            cmd += ["-device",f"loader,file={path(bundle)},addr=0x50000000,force-raw=on"]
    if audio != "none":
        # The guest's rate, so that QEMU does not resample, and one stream, an
        # output: nothing records.
        options = f"{backend},id=sos2audio,out.frequency=48000"
        if wav:
            options += ",path=" + path(wav)
        cmd += ["-audiodev", options, "-device", "virtio-sound-device,audiodev=sos2audio,streams=1"]
    arguments = ((["sos2.storage=ram"] if ram_only else []) + ([f"sos2.jsc={jsc}"] if jsc else []) +
                 ([f"sos2.remote={remote_password(remote)}"] if remote is not None else []) + list(boot))
    cmd += ["-device", "virtio-rng-device", "-append", " ".join(arguments)]
    return cmd

def launch(parser, cmd, package, where=""):
    if not shutil.which(cmd[0]):
        parser.error(f"{cmd[0]} is missing; install {package}")
    print(f"Starting sos2{where} in QEMU. Close its window or press Ctrl-C to stop.", flush=True)
    os.execvp(cmd[0], cmd)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=tuple(MACHINES), default=os.environ.get("SOS2_ARCH", "arm32"),
                        help="QEMU machine and kernel (default: SOS2_ARCH or arm32)")
    parser.add_argument("--machine", choices=("qemu", "pc", "bios"), default="qemu",
                        help="pc: a PC (q35 with OVMF) started from --stick; bios: a BIOS-era PC as v86 has, "
                             "started from --kernel and --bundle (make x86's); --arch does not apply")
    parser.add_argument("--kernel", type=Path, help="--machine bios: make x86's sos2-x86.bzimage")
    parser.add_argument("--stick", type=Path, help="the USB stick image make x64 builds, for --machine pc")
    parser.add_argument("--nic", choices=("e1000e", "igb"), default="e1000e",
                        help="--machine pc's network card: e1000e (the 82574L) or igb (the 82576, as Intel's I225 "
                             "is driven)")
    parser.add_argument("--pointer", choices=("tablet", "mouse"), default="tablet",
                        help="--machine pc: a USB tablet (absolute, follows the window's pointer) or "
                             "a USB mouse (relative, as a PC's)")
    parser.add_argument("--ram-only",action="store_true",help="temporary session; ignore disks and keep website data in RAM")
    parser.add_argument("--cpus",type=int,choices=range(1,9),metavar="N",
                        help="CPU cores: 1-4, or 1-8 for arm64, x64 and --machine pc or bios (default: 4; 1 "
                             "with --machine bios, as v86 has)")
    parser.add_argument("--graphics",choices=('ramfb','virtio-gpu','virgl'),default=None,
                        help='RAM framebuffer, 2D transport or GPU composition; drawing uses Skia on the CPU '
                             '(default: ramfb, or virtio-gpu for x64, whose microvm has no ramfb)')
    parser.add_argument("--accel",choices=('kvm','tcg'),
                        help='x64 and --machine pc or bios only: KVM (the default where /dev/kvm is usable) or '
                             'TCG emulation')
    parser.add_argument("--jsc", metavar="OPTIONS",
                        help="JavaScriptCore options for pages, comma-separated: on arm64 and x64 "
                             "useJIT=false runs the interpreter, useDFGJIT=false stops at the baseline JIT "
                             "(ARM32 runs the interpreter alone)")
    parser.add_argument("--display", default="gtk", choices=("gtk", "sdl"))
    parser.add_argument("--screen", metavar="WIDTHxHEIGHT",
                        help="the screen's size, whose shape sets the desktop's width: virtio-gpu's and "
                             "virgl's display, or with --machine pc the VGA mode offered first "
                             "(default: 1280x720, a 16:9 desktop, as ramfb's always is)")
    parser.add_argument("--audio", metavar="OUTPUT",
                        help="sound through pa (PulseAudio, or PipeWire's PulseAudio server), pipewire, alsa "
                             "or sdl; wav:FILE records it; none has no sound device, so pages play silently "
                             "as on the phone and the tablet (default: pa or pipewire when one runs, else none)")
    parser.add_argument("--remote", metavar="PASSWORD",
                        help="use this VNC and FTP password of 1-8 characters at boot and forward both servers "
                             "to localhost (--remote-port, --files-port). The desktop shows the device's saved or "
                             "generated password")
    parser.add_argument("--remote-port", type=int, metavar="PORT",
                        help="this computer's port that reaches SOS2's remote desktop, for this computer alone "
                             "(default: 5900 with --remote, else none)")
    parser.add_argument("--files-port", type=int, metavar="PORT",
                        help="this computer's port that reaches SOS2's file server (FTP), for this computer alone, "
                             f"with its data ports {FILE_SERVER_DATA_PORTS[0]}-{FILE_SERVER_DATA_PORTS[-1]} at the "
                             "same numbers (default: 2121 with --remote, else none)")
    parser.add_argument("--bundle", type=Path, help="read-only resource image: loaded at 0x50000000 on arm32, the "
                                                    "initrd on arm64, x64 and --machine bios (raw or "
                                                    "SORZ-compressed)")
    parser.add_argument("--disk", type=Path, help="existing writable disk image; make run STORAGE=persistent creates one "
                                                  "safely; with --machine bios a v86 data disk (make x86-run "
                                                  "STORAGE=persistent)")
    args = parser.parse_args()
    if args.bundle and not args.bundle.is_file():
        parser.error("--bundle must be an existing resource image")
    if args.disk and not args.disk.is_file():
        parser.error("--disk must be an existing disk image; the launcher never formats disks")
    cpus = args.cpus or (1 if args.machine == "bios" else 4)
    try:
        if args.machine == "pc":
            if not args.stick or not args.stick.is_file():
                parser.error("--machine pc needs --stick, the image make x64 builds")
            if args.bundle or args.disk or args.ram_only or args.jsc or args.graphics or \
                    args.remote is not None:
                parser.error("--machine pc starts the stick's own system: --bundle, --disk, --ram-only, --jsc, "
                             "--graphics and --remote are for the QEMU machines")
            launch(parser, pc_command(args.stick, display=args.display, cpus=cpus, audio=args.audio,
                                      accel=args.accel, pointer=args.pointer, screen=args.screen, nic=args.nic,
                                      remote_port=args.remote_port, files_port=args.files_port),
                   "qemu-system-x86_64", " on a PC")
        if args.machine == "bios":
            if not args.kernel or not args.kernel.is_file() or not args.bundle:
                parser.error("--machine bios needs --kernel and --bundle, the files make x86 builds")
            if args.ram_only or args.jsc or args.graphics or args.screen or args.audio:
                parser.error("--machine bios starts make x86's system as v86 would: --ram-only, --jsc, "
                             "--graphics, --screen and --audio do not apply")
            # Keep each launch's boot arguments and optional password private.
            # The file disappears when QEMU closes its inherited descriptor.
            with tempfile.TemporaryFile() as kernel_copy:
                os.set_inheritable(kernel_copy.fileno(), True)
                launch(parser, bios_command(args.kernel, args.bundle, display=args.display, cpus=cpus,
                                            accel=args.accel, disk=args.disk, remote=args.remote,
                                            remote_port=args.remote_port, files_port=args.files_port,
                                            kernel_copy=kernel_copy),
                       "qemu-system-i386", " on a BIOS PC")
        cmd = command(display=args.display, graphics=args.graphics, bundle=args.bundle, disk=args.disk,
                      ram_only=args.ram_only, cpus=cpus, arch=args.arch, jsc=args.jsc, audio=args.audio,
                      accel=args.accel, screen=args.screen, remote=args.remote, remote_port=args.remote_port,
                      files_port=args.files_port)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if not Path(cmd[cmd.index("-kernel")+1]).is_file():
        parser.error("kernel image is missing; run make all" + ("" if args.arch == "arm32" else " ARCH=" + args.arch))
    launch(parser, cmd, MACHINES[args.arch][1])

if __name__ == "__main__":
    main()
