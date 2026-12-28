# SOS2 (𝚂mall Oper𝚊ting Syste𝚖 v2)

SOS2 is a web-first operating system with a kernel of its own, without
Linux. Web pages run in a port of WPE WebKit 2.54.4, a process for each.
Native apps are written in C or [Rabbit2](docs/rabbit2.md) and built on the
device itself, in Shell.

| System | Runs on | JavaScript |
|---|---|---|
| arm32 | QEMU, Xiaomi [Redmi 2](docs/redmi2.md) (MSM8916, WT88047), [Nexus 5](docs/nexus5.md) (hammerhead) | interpreter; JIT [when asked](docs/manual.md#boot-arguments) |
| arm64 | QEMU, natively on [Macs with Apple silicon](#on-a-mac), [Galaxy Tab A7 Lite](docs/gta7lite.md) (SM-T220) | JIT |
| [x64](docs/x64.md) | QEMU, PCs with UEFI and a [SATA disk](docs/x64.md#install-beside-linux-and-windows) | JIT |
| [x86](docs/x86.md), 32-bit | the [v86](docs/x86.md#on-copysh) emulator in a web browser, QEMU | interpreter |

## Building

SOS2 is built on Linux with these, all from the distribution:

| For | Needs |
|---|---|
| everything | Python 3.12+, GNU Make, a C compiler |
| arm32 | `arm-none-eabi-` GCC and G++ with C++23 (GCC 14.2), `qemu-system-arm` |
| arm64 | `gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu`, `qemu-system-aarch64` |
| x64 | GCC, G++, `qemu-system-x86_64` |
| x86 | as x64, plus `gcc-multilib` and `qemu-system-i386` |
| `make engine` | CMake, Ninja, Meson, Ruby, Perl with JSON::PP, gperf, Bison, flex, Python's Mako, pkg-config, patch; NASM for x64 and x86 |
| `make redmi2`, `make nexus5` | `dtc` |
| `make x64-run` | OVMF |
| `make build/host/install-pc` | libblkid's development files |

```sh
make fetch     # download the engine's pinned sources
make engine    # build WebKit, the programs and the system bundle
make run       # build the kernel and start the desktop in QEMU
make help      # every target and option
```

`ARCH=arm32`, `arm64` or `x64` chooses the system; by default it is this
computer's own. QEMU runs x64 under KVM where `/dev/kvm` is usable.
`make run` keeps data in RAM, and with `STORAGE=persistent` in `build/disks`.
`RUN_ARGS` passes on options such as `--cpus 1`; `python3 -m tools.qemu -h`
lists them.

A device's image takes the engine of its architecture. These build both, and
the device's document says how to install the result:

```sh
make engine redmi2   # or nexus5, gta7lite: boot image and installed system
make engine x64      # a PC's partition, its loader and an update
make engine x86      # the kernel, initrd and data disk for v86
```

Only `make fetch`, `make sdk-fetch` and `make wpt-fetch` download anything.
No target touches a device, and `make clean` deletes all of `build`, with
the downloads and QEMU's disks.

### On a Mac

A Mac with Apple silicon runs the arm64 system natively, under
Hypervisor.framework. `make engine mac` on Linux puts the kernel, the engine
and `sos2.command`, their launcher, into `build/mac`. Copy the folder to the
Mac, for example with `rsync -a build/mac/ HOST:sos2/`, install QEMU 10.2 or
later there (`brew install qemu`) and open `sos2.command` from Finder or
Terminal. Options after it go to QEMU: `sos2.command -smp 2` runs two CPUs.
Data stays in RAM.

## Source map

| Folder | Contents |
|---|---|
| `kernel` | the kernel, with the desktop, the file system, the network and the remote services; `build.mk` builds each machine's |
| `arch` | what each architecture needs; `arm` holds what arm32 and arm64 share |
| `boards` | each machine's start and drivers; `qcom` holds what the two phones share |
| `sdk` | what programs are built from: the system calls (`sdk/include/user_abi.h`), the C and C++ runtime, graphics, terminal and OpenGL ES libraries, Rabbit2 |
| `programs` | the browser, Shell with its editor and coding agent, Update, and the HTTP client they share |
| `engine` | builds the SDK, WebKit and the programs from pinned upstream sources (`sources.json`), with `patches` to their files and files of our own in `port` |
| `tools` | starts QEMU, packages and publishes each device's system, works with a running one over the network (`remote.py`) |
| `tests` | the Web Platform Tests' runner, and tests of the remote desktop and of trial starts |
| `third_party` | vendored libraries and device firmware, with their licenses and sources |

## Documentation

- [Manual](docs/manual.md): how to use SOS2, how to write apps, the system
  calls.
- [Rabbit2](docs/rabbit2.md): the language for small apps and games.
- [Architecture](docs/architecture.md): how the system works.
- [GPU](docs/gpu.md): OpenGL ES and WebGL on the phones' Adrenos, PCs' Intel
  Gen9 and the CPU.
- [Redmi 2](docs/redmi2.md), [Nexus 5](docs/nexus5.md),
  [Galaxy Tab A7 Lite](docs/gta7lite.md), [x64](docs/x64.md),
  [x86](docs/x86.md): building for each, installing and its hardware.
- [Web Platform Tests](docs/wpt.md): what the browser passes, and the runner.
- [Roadmap](docs/roadmap.md): what is missing.
