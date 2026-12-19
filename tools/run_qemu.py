#!/usr/bin/env python3
"""Launch SOS2 in QEMU with optional writable storage: QEMU's ARM machine, its
AArch64 one with --arch arm64, or its x64 microvm with --arch x64; or, with
--machine pc, a PC (q35 with OVMF's UEFI) started from a SATA disk
as in make x64-run; or, with --machine bios, the 32-bit system on a BIOS-era PC
as the v86 emulator has one, started from the bzImage and initrd that make
x86 builds."""
import argparse
import functools
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import tempfile
from host_tools import create_if_missing, host_arch

ROOT = Path(__file__).resolve().parents[1]

# Per architecture: QEMU binary (and its override variable), CPU, CPU limit,
# RAM (the arm32 page pool, 640 MiB, about the Redmi 2's, is fixed in
# arch/arm32/resources.ld; arm64's spans the free stretches the DTB reports).
MACHINES = {"arm32": ("QEMU_ARM32", "qemu-system-arm", "cortex-a15", 4, "2G"),
            "arm64": ("QEMU_ARM64", "qemu-system-aarch64", "cortex-a53", 8, "2G"),
            # The CPU follows the accelerator (x86_cpu).
            "x64": ("QEMU_X86_64", "qemu-system-x86_64", None, 8, "2G")}
AUDIO = ("pa", "pipewire", "alsa", "sdl", "coreaudio")
# Apple silicon: Hypervisor.framework runs the arm64 system natively; Homebrew's
# QEMU draws through Cocoa and plays through Core Audio.
MAC = platform.system() == "Darwin"
DISPLAY = "cocoa" if MAC else "gtk"
WINDOW_DISPLAYS = ("gtk", "sdl", "cocoa")

def display_option(display, *, show_cursor=False):
    """A QEMU -display argument; show_cursor keeps the host cursor visible
    over windows whose guest draws none of its own (virtio-tablet)."""
    if show_cursor and display.split(",", 1)[0] in WINDOW_DISPLAYS and "show-cursor=" not in display:
        return f"{display},show-cursor=on"
    return display

def default_audio(display):
    """With a window, PulseAudio's server, which PipeWire also provides, else
    PipeWire's own: QEMU stops at start when its server is missing. Without a
    window or either server, no sound device."""
    if display.split(",", 1)[0] not in WINDOW_DISPLAYS:
        return "none"
    if MAC:
        return "coreaudio"
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    if os.environ.get("PULSE_SERVER") or (runtime / "pulse/native").exists():
        return "pa"
    return "pipewire" if (runtime / "pipewire-0").exists() else "none"

def kvm_usable():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)

def native_accel(arch):
    """The accelerator that runs arch natively here, else TCG: KVM for x64
    on x86-64 Linux, HVF for arm64 on Apple silicon."""
    if arch == "x64" and host_arch() == "x64" and kvm_usable():
        return "kvm"
    if arch == "arm64" and MAC and host_arch() == "arm64":
        return "hvf"
    return "tcg"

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

# Guest ports and their localhost defaults with --remote.
REMOTE_DESKTOP = kernel_numbers("remote_desktop.h", "REMOTE_DESKTOP")
FILE_SERVER = kernel_numbers("file_server.h", "FILE_SERVER")
TELNET = kernel_numbers("telnet.h", "TELNET")
FILE_SERVER_DATA_PORTS = range(FILE_SERVER["DATA_PORT"], FILE_SERVER["DATA_PORT"] + FILE_SERVER["SESSIONS"])
REMOTE_PORT = REMOTE_DESKTOP["PORT"]
FILES_PORT = 2121
TELNET_PORT = 2323

def network(remote=False, remote_port=None, files_port=None, telnet_port=None):
    """Forward selected services to localhost; remote forwards all three by
    default. FTP data ports keep the guest port numbers."""
    if remote:
        remote_port = REMOTE_PORT if remote_port is None else remote_port
        files_port = FILES_PORT if files_port is None else files_port
        telnet_port = TELNET_PORT if telnet_port is None else telnet_port
    ports = []
    for option, port, guest in (("--remote-port", remote_port, REMOTE_DESKTOP["PORT"]),
                                ("--files-port", files_port, FILE_SERVER["PORT"]),
                                ("--telnet-port", telnet_port, TELNET["PORT"])):
        if port is None:
            continue
        if not 1024 <= port <= 65535:
            raise ValueError(f"{option}: 1024-65535")
        ports.append((port, guest))
    if files_port:
        ports.extend((port, port) for port in FILE_SERVER_DATA_PORTS)
    return "user,id=sos2net" + "".join(
        f",hostfwd=tcp:127.0.0.1:{host}-:{guest}" for host, guest in ports)

def scale_argument(scale):
    """Validate --scale so it cannot inject extra kernel boot arguments."""
    if not re.fullmatch(r'native|[0-9]+(?:\.[0-9]+)?', scale):
        raise ValueError('--scale: expected "native" or a positive number such as 1 or 1.5')
    return scale

def screen_size(screen, *, vga=False):
    """WIDTHxHEIGHT as two numbers: a screen's shape sets the desktop's width
    (kernel/display.c)."""
    width, _, height = screen.partition("x")
    if not (width.isdigit() and height.isdigit() and 320 <= int(width) <= 7680
            and 240 <= int(height) <= 4320):
        raise ValueError("--screen: WIDTHxHEIGHT, such as 1280x720 or 1920x1200")
    # QEMU's VGA device truncates the width to whole groups of eight
    # pixels, but OVMF uses the advertised width for the framebuffer stride.
    # Offer a supported mode so both agree on where each row starts.
    width = int(width)
    if vga:
        width = (width + 4) // 8 * 8
    return width, int(height)

def pc_command(disk, display=DISPLAY, cpus=4, audio=None, accel=None, pointer="tablet", screen=None,
               nic="e1000e", net=None):
    """Boot q35 from its onboard AHCI controller. OVMF stores variables
    beside the disk. Use a GOP framebuffer, USB keyboard and pointer on
    xHCI, Intel networking and optional HD Audio. net: network's netdev,
    by default with nothing forwarded."""
    if nic not in ("e1000e", "igb"):
        raise ValueError("--nic: e1000e or igb")
    accel = accel or native_accel("x64")
    if accel == "hvf":
        raise ValueError("--accel hvf runs only the arm64 system")
    if not 1 <= cpus <= MACHINES["x64"][3]:
        raise ValueError(f"CPU count must be between 1 and {MACHINES['x64'][3]}")
    code, template = ovmf()
    variables = Path(disk).resolve().with_name("ovmf-vars.fd")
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
           "-device", "VGA" + (",xres=%d,yres=%d" % screen_size(screen, vga=True) if screen else ""),
           "-device", "qemu-xhci,id=xhci",
           "-drive", f"if=none,id=sata,format=raw,file={path(disk)}",
           "-device", "ide-hd,bus=ide.0,drive=sata,bootindex=0",
           "-device", "usb-kbd,bus=xhci.0", "-device", f"usb-{pointer},bus=xhci.0",
           "-netdev", net or network(),
           "-device", f"{nic},netdev=sos2net,mac=52:54:00:53:4f:53"]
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

def bios_command(kernel, initrd, display=DISPLAY, cpus=1, accel=None, disk=None, net=None, *,
                 kernel_copy):
    """A BIOS-era PC as v86 emulates one, started as v86 starts a bzImage:
    QEMU's i440fx PC, whose SeaBIOS runs the bzImage's real-mode setup; the
    initrd at 64 MiB, where v86 puts it (QEMU's own choice would be the top of
    RAM), through a private copy of the bzImage whose header already names
    it; std VGA, whose Bochs mode the kernel sets; the PS/2 keyboard and
    mouse; an NE2000; one CPU, as v86 has, unless more are asked for; 2 GiB,
    all the kernel maps; and disk, a data disk (make x86's sos2-x86-data.img
    or a copy), as the primary IDE channel's first disk, where v86 puts its
    hard disk image. See network for forwarding."""
    accel = accel or native_accel("x64")
    if accel == "hvf":
        raise ValueError("--accel hvf runs only the arm64 system")
    if not 1 <= cpus <= 8:
        raise ValueError("CPU count must be between 1 and 8")
    image = bytearray(Path(kernel).read_bytes())
    if len(image) < RAMDISK_FIELDS + 8:
        raise ValueError("--kernel is too small to be a bzImage; run make x86")
    struct.pack_into("<II", image, RAMDISK_FIELDS, V86_INITRD, Path(initrd).stat().st_size)
    kernel_copy.write(image)
    kernel_copy.flush()
    kernel_path = f"/dev/fd/{kernel_copy.fileno()}" if MAC else f"/proc/self/fd/{kernel_copy.fileno()}"
    return [os.environ.get("QEMU_I386", "qemu-system-i386"), "-name", "sos2", "-machine", "pc",
            "-cpu", x86_cpu(accel), "-accel", accel, "-smp", str(cpus), "-m", "2G", "-nodefaults",
            "-vga", "std", "-display", display, "-serial", "none", "-monitor", "none",
            "-kernel", kernel_path, "-device", f"loader,file={path(initrd)},addr={V86_INITRD:#x},force-raw=on",
            "-netdev", net or network(),
            "-device", "ne2k_pci,netdev=sos2net,mac=52:54:00:53:4f:53"] + \
        (["-drive", f"file={path(disk)},if=ide,index=0,format=raw"] if disk else [])

@functools.lru_cache(maxsize=4)
def arm_virt_machine(qemu_binary):
    """Prefer virt-10.2 when QEMU supports it; fall back to virt on older releases."""
    try:
        output = subprocess.run([qemu_binary, "-machine", "help"], check=True,
                                capture_output=True, text=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return "virt-10.2"
    for line in output.splitlines():
        if line.split(None, 1)[:1] == ["virt-10.2"]:
            return "virt-10.2"
    return "virt"


def command(display=DISPLAY, bundle=None, disk=None, ram_only=False, cpus=4, arch="arm32",
            jsc=None, audio=None, accel=None, screen=None, boot=(), net=None, virt=None):
    """Build QEMU's command line with extra sos2.* boot arguments. net:
    network's netdev, by default with nothing forwarded. virt is the ARM
    machine type: by default arm_virt_machine's for this host's QEMU."""
    variable, binary, cpu, limit, memory = MACHINES[arch]
    qemu = os.environ.get(variable, binary)
    x64 = arch == "x64"
    accel = accel or native_accel(arch)
    if accel == "kvm" and not x64:
        raise ValueError("--accel kvm runs only the x64 system")
    if accel == "hvf" and arch != "arm64":
        raise ValueError("--accel hvf runs only the arm64 system")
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
    if x64:
        # QEMU's microvm, booted through the kernel's PVH note: virtio-mmio
        # devices as on the ARM machines, ACPI's MADT for the CPUs, the PIT
        # and the CMOS clock; no 8259 and no serial port.
        machine = ["-machine", "microvm,acpi=on,rtc=on,pit=on,pic=off,isa-serial=off",
                   "-cpu", x86_cpu(accel), "-accel", accel]
        kernel = ROOT / f'build/resources-{arch}/kernel.elf'
    else:
        virt = virt or arm_virt_machine(qemu)
        # GICv2, which QEMU offers under HVF only with its own GIC model: the
        # default up to virt-11.0.
        machine = ["-machine", f"{virt},secure=off,virtualization=off,gic-version=2",
                   "-cpu", "host" if accel == "hvf" else cpu, "-accel", accel]
        kernel = ROOT / f'build/resources-{arch}/kernel.img'
    cmd = [qemu,
           "-name", "sos2", *machine, "-smp", str(cpus), "-m", memory,
           "-kernel", str(kernel),
           "-display", display_option(display, show_cursor=True), "-serial", "none", "-monitor", "none",
           "-nic", "none", "-global", "virtio-mmio.force-legacy=false",
           "-netdev", net or network(),
           "-device","virtio-net-device,netdev=sos2net,id=sos2net,mac=52:54:00:53:4f:53"]
    width, height = screen_size(screen or "1280x720")
    cmd += ["-device", f"virtio-gpu-device,id=sos2gpu,xres={width},yres={height},max_outputs=1"]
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
                 list(boot))
    cmd += ["-device", "virtio-rng-device", "-append", " ".join(arguments)]
    return cmd

def launch(parser, cmd, package, where=""):
    if not shutil.which(cmd[0]):
        parser.error(f"{cmd[0]} is missing; install {package}")
    print(f"Starting sos2{where} in QEMU. Close its window or press Ctrl-C to stop.", flush=True)
    os.execvp(cmd[0], cmd)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=tuple(MACHINES), default=os.environ.get("SOS2_ARCH") or host_arch(),
                        help="QEMU machine and kernel (default: SOS2_ARCH, else the host's own system)")
    parser.add_argument("--machine", choices=("qemu", "pc", "bios"), default="qemu",
                        help="pc: a PC (q35 with OVMF) started from --disk; bios: a BIOS-era PC as v86 has, "
                             "started from --kernel and --bundle (make x86's); --arch does not apply")
    parser.add_argument("--kernel", type=Path, help="--machine bios: make x86's sos2-x86.bzimage")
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
    parser.add_argument("--accel",choices=('kvm','hvf','tcg'),
                        help='native execution, the default where the host can: KVM for x64 and --machine pc or '
                             'bios where /dev/kvm is usable, HVF for arm64 on Apple silicon; or TCG emulation')
    parser.add_argument("--jsc", metavar="OPTIONS",
                        help="JavaScriptCore options for pages, comma-separated: on arm64 and x64 "
                             "useJIT=false runs the interpreter, useDFGJIT=false stops at the baseline JIT "
                             "(ARM32 runs the interpreter alone)")
    parser.add_argument("--display", default=DISPLAY, choices=("gtk", "sdl", "cocoa", "none"),
                        help="QEMU window backend (default: cocoa on macOS, else gtk), or none for a headless run")
    parser.add_argument("--screen", metavar="WIDTHxHEIGHT",
                        help="the screen's size, whose shape sets the desktop's width: virtio-gpu's "
                             "display, or with --machine pc the VGA mode offered first, "
                             "with width rounded to the nearest multiple of 8 "
                             "(default: 1280x720, a 16:9 desktop)")
    parser.add_argument("--scale", metavar="SCALE",
                        help="draw the desktop, pages and apps at this many of the screen's "
                             "pixels to each of the desktop's, scaled to the screen, or native "
                             "for its own, the default (the sos2.scale= boot argument; over 1, "
                             "virtio-gpu shows the window's pixels, up to 1920x1080)")
    parser.add_argument("--audio", metavar="OUTPUT",
                        help="sound through pa (PulseAudio, or PipeWire's PulseAudio server), pipewire, alsa "
                             "sdl or coreaudio; wav:FILE records it; none has no sound device, so pages play silently "
                             "as on the phone and the tablet (default: coreaudio on macOS, else pa or pipewire when one runs, else none)")
    parser.add_argument("--remote", action="store_true",
                        help="forward VNC, FTP and Telnet to localhost (no password)")
    parser.add_argument("--remote-port", type=int, metavar="PORT",
                        help="this computer's port that reaches SOS2's remote desktop, for this computer alone "
                             "(default: 5900 with --remote, else none)")
    parser.add_argument("--files-port", type=int, metavar="PORT",
                        help="this computer's port that reaches SOS2's file server (FTP), for this computer alone, "
                             f"with its data ports {FILE_SERVER_DATA_PORTS[0]}-{FILE_SERVER_DATA_PORTS[-1]} at the "
                             "same numbers (default: 2121 with --remote, else none)")
    parser.add_argument("--telnet-port", type=int, metavar="PORT",
                        help="localhost port for the SOS2 Shell over Telnet "
                             "(default: 2323 with --remote, else none)")
    parser.add_argument("--bundle", type=Path, help="read-only resource image: loaded at 0x50000000 on arm32, the "
                                                    "initrd on arm64, x64 and --machine bios (raw or "
                                                    "SORZ-compressed)")
    parser.add_argument("--disk", type=Path, help="existing writable disk image; make run STORAGE=persistent creates one "
                                                  "safely; with --machine pc a full SATA disk (make x64-run); "
                                                  "with --machine bios a v86 data disk (make x86-run "
                                                  "STORAGE=persistent)")
    args = parser.parse_args()
    if args.bundle and not args.bundle.is_file():
        parser.error("--bundle must be an existing resource image")
    if args.disk and not args.disk.is_file():
        parser.error("--disk must be an existing disk image; the launcher never formats disks")
    cpus = args.cpus or (1 if args.machine == "bios" else 4)
    try:
        net = network(args.remote, args.remote_port, args.files_port, args.telnet_port)
        if args.machine == "pc":
            if not args.disk:
                parser.error("--machine pc needs a SATA --disk with a GPT and ESP. Use make x64-run")
            if args.bundle or args.ram_only or args.jsc:
                parser.error("--machine pc boots from SATA. Omit --bundle, --ram-only and --jsc")
            launch(parser, pc_command(args.disk, display=args.display, cpus=cpus, audio=args.audio,
                                      accel=args.accel, pointer=args.pointer, screen=args.screen, nic=args.nic,
                                      net=net),
                   "qemu-system-x86_64", " on a PC")
        if args.machine == "bios":
            if not args.kernel or not args.kernel.is_file() or not args.bundle:
                parser.error("--machine bios needs --kernel and --bundle, the files make x86 builds")
            if args.ram_only or args.jsc or args.screen or args.audio:
                parser.error("--machine bios starts make x86's system as v86 would: --ram-only, --jsc, "
                             "--screen and --audio do not apply")
            # The file disappears when QEMU closes its inherited descriptor.
            with tempfile.TemporaryFile() as kernel_copy:
                os.set_inheritable(kernel_copy.fileno(), True)
                launch(parser, bios_command(args.kernel, args.bundle, display=args.display, cpus=cpus,
                                            accel=args.accel, disk=args.disk, net=net,
                                            kernel_copy=kernel_copy),
                       "qemu-system-i386", " on a BIOS PC")
        cmd = command(display=args.display, bundle=args.bundle, disk=args.disk,
                      ram_only=args.ram_only, cpus=cpus, arch=args.arch, jsc=args.jsc, audio=args.audio,
                      accel=args.accel, screen=args.screen, net=net,
                      boot=[f"sos2.scale={scale_argument(args.scale)}"] if args.scale else ())
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if not Path(cmd[cmd.index("-kernel")+1]).is_file():
        parser.error("kernel image is missing; run make all" +
                     ("" if args.arch == host_arch() else " ARCH=" + args.arch))
    launch(parser, cmd, MACHINES[args.arch][1])

if __name__ == "__main__":
    main()
