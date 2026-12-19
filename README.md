# SOS2 (𝚂mall Oper𝚊ting Syste𝚖 v2)

SOS2 is a web-first operating system. You can open web pages or use Shell
to write and build your own C and [Rabbit2](docs/rabbit2.md) apps.
WebKit (WPE WebKit 2.54.4, built as the `SOS2` port) runs one process per
page on SOS2's own kernel, with no Linux.

| System | Runs on | JavaScript |
|---|---|---|
| ARM32 | QEMU, Xiaomi [Redmi 2](docs/redmi2.md) (MSM8916, WT88047), [Nexus 5](docs/nexus5.md) (hammerhead) | interpreter |
| AArch64 | QEMU, natively on [Macs with Apple silicon](#on-a-mac), [Galaxy Tab A7 Lite](docs/gta7lite.md) (SM-T220) | JIT |
| [x64](docs/x64.md) | QEMU's microvm and UEFI PCs with a [SATA partition](docs/x64.md#install-beside-linux-and-windows) | JIT |
| [x86](docs/x86.md), 32-bit | the [v86](docs/x86.md#on-copysh) emulator in a browser; QEMU's BIOS PC | interpreter |

## Using it

- The desktop's top bar has **WI-FI**, **REMOTE**, **UPDATE**, CPU/RAM
  usage, the UTC date and time, and the battery. Below the address field are
  open browser pages, the app dock
  and the Shell dock. Each list has its own `<` and `>` buttons.
- Tap **+** in the Shell dock to open a new
  [command prompt](docs/manual.md#shell). Tap a numbered Shell to resume it.
  Run `create hello`, then `edit /apps/hello/src/main.ra2`.
  Type `func main() { print("Hello"); }`,
  press **Ctrl+S** then **Ctrl+Q**, and run `build hello`. On a touchscreen,
  tap the same shortcuts in the editor. Press **Home** and open
  **hello** from the dock. For C, use [main.c](docs/manual.md#building-and-installing).
  Include [`<sos2/gles.h>`](docs/manual.md#sos2glesh) to draw with OpenGL ES.
  To change the [app icon](docs/manual.md#app-icons), edit
  `/apps/hello/src/app.json` and run `build hello` again. A muted icon means
  the project has no runnable build. Use `<` and `>` to page through apps ten at a time.
  Type `rabbit2` for the interactive interpreter. The compiler, headers
  and runtimes ship in the system image.
- In Shell, run `edit /data/settings/shell.json` to [configure the coding
  agent](docs/manual.md#coding-agent). Set the API base, model and optional
  HTTPS key. The key is plain text and readable over Telnet.
  Run `agent hello` to create or edit a C or Rabbit2 app with an
  OpenAI-compatible model.
  Shell sends the model requested source, compiler diagnostics, test output
  and screenshots of the app under test. A vision model can inspect the
  screen, try keys, taps and swipes, then repeat the test after a fix.
  Shell runs each build in a separate process and installs successful
  builds in the dock. Use
  `run hello` to test the current sources yourself without installing.
- Shell sees system files in `/bin`, program data in `/data/<program>`
  and projects in `/apps/<id>`. Every process has a private `/tmp`
  that disappears when it exits.
- [VNC](docs/architecture.md#remote-desktop), [FTP](docs/architecture.md#file-transfer)
  and [Telnet](docs/architecture.md#telnet) start together. Clients on other
  subnets can connect if they can reach the device. Use the address on
  **REMOTE**. This screen also shows the ports and connected clients.
  **TURN OFF** disconnects everyone and **TURN ON** restarts all three
  services.
- Use `telnet ADDRESS` for a separate Shell, or any user name for FTP.
  **Restrict access to trusted networks.** No service asks for a password,
  and none is encrypted: SOS2 is for personal use. Telnet gives full Shell
  access, including changes to built apps and the installed system.
- Screens are landscape, laid out 480 pixels tall and drawn at their own
  resolution. Hold the phones and the tablet sideways, top to the left.
- Each page or app is an isolated process. Its top bar has **Close**,
  **Home**, the title, CPU/RAM usage, the UTC date and time, and the battery.
  Home shows the desktop
  (Alt+Home in QEMU). A web page also has a side bar on the left with
  **Back**, **Refresh** and **Copy**. Hold a finger on text to select it.
  The power button toggles standby.
- To paste into a field, Shell or the editor, tap **Paste** beside **Hide**
  on the touch keyboard or press **Ctrl+V**. Shell and Rabbit2 take the
  first line and wait for Enter. The editor accepts multiple lines.
- Pages get HTML, CSS, JavaScript, images, Latin text and web fonts over
  verified HTTPS, with cookies and web storage. They draw on the CPU.
  WebGL 1 and 2 draw on the CPU, the phones' Adreno GPUs, or x64 PCs'
  Intel Gen9 integrated GPUs ([WebGL](docs/gpu.md#webgl)).
- The Redmi 2 lasts about two weeks in standby. [Installed](docs/redmi2.md#installing),
  it downloads system updates from
  [GitHub Pages](https://freshpsam.github.io/sos2/).

## Building

| For | Needs |
|---|---|
| Everything | Linux, Python 3.12+, GNU Make, `dtc`, host C and C++ compilers |
| `ARCH=arm32` | `arm-none-eabi-` GCC/G++ with C++23 (GCC 14.2), `qemu-system-arm` 10.2+ |
| `ARCH=arm64` | `aarch64-linux-gnu-` GCC/G++ (`gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu`), `qemu-system-aarch64` |
| `ARCH=x64` | the host's GCC/G++, NASM, `qemu-system-x86_64`; `/dev/kvm` for KVM |
| `ARCH=x86` | as x64, plus `gcc-multilib` and `qemu-system-i386` |
| `make x64-run` | OVMF |
| `make build/host/install-pc` | libblkid development headers |
| `make engine` | CMake, Ninja, Meson, Ruby, Perl with JSON::PP, gperf, Bison, flex, Python's Mako, pkg-config, patch |

The host compilers come from the distro. AArch64, x64 and x86 use its GCC and binutils
through small bare-metal shims (`tools/system_tools.py` names any missing
package).

```sh
make           # the QEMU kernel and filesystem tools
make fetch     # download the engine's pinned sources and the Adreno firmware
make engine    # build the runtime, WebKit, Update, Shell and system bundle
make run       # start the desktop in QEMU, its data in RAM
make redmi2    # the Redmi 2's boot.img, installed system
make nexus5    # the Nexus 5's boot.img, installed system
make gta7lite  # the Galaxy Tab A7 Lite's boot.img and installed system
make x64       # the PC's SATA partition image, EFI loader and update
make x86       # the 32-bit system for the v86 emulator: bzImage, initrd, data disk
make mac       # the AArch64 system and its launcher for a Mac with Apple silicon
make x64-run   # boot the PC build on a temporary q35 SATA disk
make x86-run   # boot the v86 build on QEMU's BIOS PC
make publish   # publish built system releases to gh-pages
make help      # every target and option
make clean     # delete build/, downloads and QEMU disks included
```

The dock starts empty. [Build apps in Shell](docs/manual.md#building-and-installing)
on the device or in QEMU. Use `make run STORAGE=persistent` to keep your
sources, builds and data across emulator restarts.

The download targets are `make fetch`, `make sdk-fetch` and `make wpt-fetch`. No target touches a
phone or tablet.
`ARCH` defaults to the host's own system: x64 on x86-64, which QEMU runs
natively under KVM where `/dev/kvm` is usable, and arm64 on AArch64.
`ARCH=arm32`, `arm64` or `x64` picks another; device targets set it
themselves (`make ARCH=x86 engine` builds x86's engine). Use
`make run ARCH=x64 STORAGE=persistent` to keep data on a microvm disk.
`make x64-run` uses the installed system on a fresh virtual SATA disk
that goes away when QEMU closes. `DISK_MIB` sets the size of a new QEMU
disk in MiB. The default is 4096 (194 for x86/v86).
`RUN_ARGS` passes options such as `--cpus 1` to
`tools/run_qemu.py`.

### On a Mac

A Mac with Apple silicon runs the AArch64 system natively, under
Hypervisor.framework. `make mac` builds it on Linux into `build/mac`: the
kernel, the engine and `sos2.command`, which starts them in QEMU with a
window and sound. Copy the folder to the Mac, for example with
`rsync -a build/mac/ HOST:sos2/`, install QEMU 10.2 or later there
(`brew install qemu`) and open `sos2.command` from Finder or Terminal.
Options after it go to QEMU: `sos2.command -smp 2` runs two CPUs. As with
`make run`, data stays in RAM.

## Source map

| Path | Contents |
|---|---|
| `kernel`, `include` | the kernel and the desktop; `kernel/main.c` starts it and runs the main loop |
| `arch` | each architecture's part |
| `kernel/qemu_board.c`, `boards/*/kernel_board.c` | QEMU's and each board's part (`include/kernel_board.h`) |
| `kernel/boot_handoff.c`, `kernel/usb` | the devices' bootloader handoff checks; USB fastboot, keyboards and mice, the phones' EHCI host |
| `boards/redmi2`, `nexus5`, `gta7lite`, `pc` | each device's drivers |
| `boards/qcom` | what the Qualcomm phones share: I2C, the SD host controller, secure monitor calls |
| `boot/uefi` | SOS2's UEFI loader for PCs |
| `sdk` | the C/C++ runtime, syscall interface, terminal library, and the Rabbit2 compiler, VM and game runtime |
| `programs/browser`, `programs/update` | the engine (`/bin/browser`) and Update (`/bin/update`) |
| `programs/shell` | Shell (`/bin/shell`), including the editor, coding agent, TinyCC and the Rabbit2 prompt |
| `tools` | build, launch, packaging and publishing scripts |
| `third_party` | vendored libraries and trust data, with their licenses; device firmware, with its source |

Each kernel links its board's drivers. ARM boards supply their hardware maps
and clock operations through `include/arm_machine.h`. Desktop services use the
peripherals supplied through `include/board_drivers.h`. Boot and CPU code uses
the family flags `SOS2_DEVICE`, `SOS2_PHONE` and `SOS2_CPU_SLEEP` where the
firmware or instruction set requires them.

## Documentation

- [Architecture](docs/architecture.md): processes, storage, networking,
  rendering, apps and updates.
- [GPU](docs/gpu.md): WebGL on the phones' Adrenos and PCs' Intel Gen9
  GPUs, and QEMU's display.
- [Web-platform-tests](docs/wpt.md): the browser's compatibility, measured
  in QEMU against a committed baseline.
- [Redmi 2](docs/redmi2.md), [Nexus 5](docs/nexus5.md),
  [Galaxy Tab A7 Lite](docs/gta7lite.md): building, installing, Wi-Fi, the
  USB link and the hardware.
- [x64](docs/x64.md): QEMU's microvm and PCs; [x86](docs/x86.md): the v86
  emulator.
- [Programmer's manual](docs/manual.md): the system calls, and the
  interface native apps are written against.
- [Rabbit2](docs/rabbit2.md): Shell's scripting language, 2D/3D game runtime and asset bundler.
- [Roadmap](docs/roadmap.md): open work.
