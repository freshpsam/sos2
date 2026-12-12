# Nexus 5

Target: LG Nexus 5 (**hammerhead**, D820: Qualcomm MSM8974, four Krait 400
cores, 2 GB) with its stock bootloader (HHZ20h), unlocked. The ARM32 system runs
[installed](#installing) in the boot partition, with its apps and files on
`userdata`, or as a RAM session from the computer (`fastboot boot`), whose data
clears at restart. Packaging only writes files on the computer.

What works:

- the desktop, held sideways with its top on the left, and touch, with a buzz
  for buttons and keys;
- [Wi-Fi](#wi-fi), open and WPA2; pages on all four cores at up to 2.26 GHz;
- the loudspeaker ([sound](#sound)), the volume keys and the battery level;
- standby on the power key: backlight, panel and radio off;
- a fastboot [USB link](#usb-link) to the computer.

## Building

```sh
make fetch && make engine    # once
make nexus5
```

- `build/nexus5/boot.img`: the RAM image (`tools/package_nexus5.py`), Android
  boot v0 with 2 KiB pages: the kernel (linked at 0x8000, zImage-shaped
  header), the device tree appended (`boards/nexus5/boot.dts`; the bootloader
  picks it by its `qcom,msm-id` of 126, 150, 0x20002), and the resources,
  engine included, as a SORZ ramdisk (22 MB, 67 MB expanded).
- `build/nexus5/boot.img.json`: the image's addresses, sizes and hashes.
- `build/nexus5-install`: the [installed system](#installing) and its update.
- `make apps ARCH=arm32` builds the separate ARM32 app catalog shared with the Redmi 2.

| Option | Effect |
| --- | --- |
| `NEXUS5_WIFI_FIRMWARE=folder` | The [Wi-Fi](#wi-fi) firmware to carry (default `third_party/nexus5-firmware`). Empty: the phone reads it from its Android system partition (`boards/nexus5/system_files.c`), and `make publish` refuses the build. |
| `NEXUS5_WIFI_PROFILE=file` | A network (open or WPA2) to join at boot, made by `tools/redmi2_wifi.py` ([provisioning](redmi2.md#provisioning)). The image then holds the network's key: keep it private. |
| `NEXUS5_ADRENO_FIRMWARE=folder` | The Adreno 330's firmware (default `build/nexus5-adreno` once `make fetch` has filled it), with which pages draw WebGL on the [GPU](gpu.md#nexus-5-adreno). Empty: on the CPU. |
| `NEXUS5_JSC=options` | JavaScriptCore options for pages, as [`REDMI2_JSC`](redmi2.md#packaging-options). |

## Starting

From the stock bootloader's fastboot (Power and Volume Down from off, or
`adb reboot bootloader` from Android):

```sh
fastboot boot build/nexus5/boot.img
```

SOS2 replaces the splash within a second; the desktop takes input about 25 s
later, 17 s of it spent expanding the resources. The stock bootloader and
SOS2's [USB link](#usb-link) are both fastboot devices: when both can be on the
bus, name one with `-s`. A RAM session never writes the eMMC, so it can
alternate with an installed system or with Android.

## Installing

A fresh installation erases Android userdata. Back up anything you need from
the phone before provisioning it. `make nexus5` produces these files in
`build/nexus5-install/`.

| File | Purpose |
| --- | --- |
| `flash-boot.img` | Bootable system with `sos2.storage=installed` |
| `userdata.img` | Empty 2 MiB SOS2 littlefs seed for a fresh installation |
| `sos2-nexus5.update` | Boot image with the updater's board, size and SHA-256 header |
| `install.json` | First-install commands, release, sizes and SHA-256 hashes |

To keep a copy of the original boot partition, start the RAM image and run
`fastboot -s nexus5 oem stage-boot`, followed by
`fastboot -s nexus5 get_staged nexus5-original-boot.img`. Keep the copy
outside `build/`. This captures the boot partition only.

Verify the two image hashes against `install.json`. From that directory, with
the phone in its unlocked stock bootloader, run the following once.

```sh
fastboot erase userdata
fastboot flash userdata userdata.img
fastboot flash boot flash-boot.img
fastboot reboot
```

### Installed storage

SOS2 uses the existing GPT partitions by name. On the 16 GB test handset
the layout is as follows. The kernel reads the capacity from each handset.

| Partition | Capacity | Contents |
| --- | ---: | --- |
| `boot` | 22 MiB | Kernel, device tree, browser, Filer, updater and read-only resources |
| `userdata` | 12.78 GiB | One littlefs volume shared by installed apps and persistent data |
| `cache` | 700 MiB | Disposable staging space for system updates. An incoming boot image starts at sector zero. |

On first installed boot, SOS2 checks the seed's layout identifier and grows
the filesystem to the partition's full 4 KiB blocks. An unprovisioned volume
leaves the phone in a RAM session. The RAM image from `fastboot boot` also
runs a RAM session.

| Path in Filer | Contents |
| --- | --- |
| `/apps/<id>/` | The active installation's read-only `program` and `launcher` (package header with the name, followed by the icon) |
| `/data/settings/` | System settings |
| `/data/profiles/browser/`, `/data/profiles/updater/`, `/data/profiles/apps/<id>/` | Persistent files. Each ordinary process sees its own profile as `/data`. |
| `/tmp/` | 24 MiB RAM filesystem, cleared at restart |

To return to Android with its original system and firmware partitions, use
the stock bootloader to flash the saved Android boot image. Run
`fastboot format userdata` and `fastboot format cache` to recreate the Android
filesystems. This erases SOS2 apps and data.

## Updates and apps

Use the system updater for subsequent releases. It streams the incoming boot
image to `cache`, flushes it and checks the stored SHA-256 before writing
`boot`. It writes and reads back the image with the first sector committed
last. If power is lost during the boot write, flash `flash-boot.img` from the
stock bootloader. This recovery only needs the boot partition.

The system update comes from `nexus5/sos2-nexus5.update` on the release site.
The Nexus 5 takes ARM32 packages from the shared `apps-arm32/index.txt`. The updater
writes each app into an inactive directory on `userdata`, verifies the stored
payload and ELF, then switches the active directory in one littlefs commit.
An interrupted download leaves the preceding version available. Updating
requires free space for both versions until the switch completes. Removing
an app also deletes its profile.

A native package can contain up to 2,147,483,647 bytes including its header
and icon. The loader reads the executable's segments directly into process
pages. Loadable segments must fit the 112 MiB ARM32 image window and available
memory. The launcher holds ten apps. The SDK writes each app package directly from its ELF executable.

## USB link

While SOS2 runs, its USB port is a fastboot device (`boards/nexus5/usb.c` and
`fastboot.c`; the protocol, shared with the tablet, in `kernel/usb/fastboot.c`)
with fastboot's generic IDs (18d1:d00d) and the serial number `nexus5`:

```sh
fastboot -s nexus5 getvar all
fastboot -s nexus5 getvar sos2-userdata-blocks   # mounted 4 KiB blocks in hex, zero in RAM
fastboot -s nexus5 oem stage-boot         # then get_staged: the boot partition
fastboot -s nexus5 reboot-bootloader      # the stock bootloader's fastboot
fastboot -s nexus5 reboot
```

The link comes up once the desktop is drawn; if it cannot, the desktop says why
(USB UNAVAILABLE). It stays up in a panic: restarts always work, and the eMMC
is read only if no service job was left waiting. While a system update writes
the boot partition, the link neither restarts the phone nor reads the
partition. `reboot-bootloader`, then the stock bootloader's `fastboot boot` or
`fastboot flash boot`, starts a new image with no hands on the phone.

## USB keyboard and mouse

A USB keyboard, a mouse, or a wireless receiver for both works in a micro-USB
OTG adapter (`boards/nexus5/usb_host.c`), one device at a time, without hubs.
The status lines say why one does not work (USB
DEVICE FAILED). The adapter grounds the ID pin, which the PM8941 reports
(read every 50 ms). Unless a powered OTG cable brings VBUS, the BQ24192
charger boosts onto it (its OTG pin is PM8941 GPIO 35). The ChipIdea
controller, taken from the fastboot link when no computer uses it, then runs
as an EHCI host (`kernel/usb/ehci.c`) whose own transaction translator takes
low- and full-speed devices. Unplugging gives the charger and the controller
back; standby turns the device off until the screen is back.

## Wi-Fi

The phone joins open and WPA2 networks on 2.4 GHz from its Wi-Fi screen. The
installed system keeps the networks it joined in its data volume; a RAM session
forgets its network at restart, unless built with `NEXUS5_WIFI_PROFILE`.

The chip, a Broadcom BCM4339, runs the firmware Android 6.0.1 (M4B30Z)
installs, 6.37.32.RC23.34.43, with the board's calibration. Images carry both
files (about 0.6 MB, checked by the packager) from
`third_party/nexus5-firmware`, taken from AOSP's `android-6.0.1_r77` tag
([UPSTREAM.md](../third_party/nexus5-firmware/UPSTREAM.md)).
`NEXUS5_WIFI_FIRMWARE` names another copy, such as the phone's own, copied with
USB debugging on:

```sh
mkdir -p build/nexus5-stock/wifi-firmware
adb pull /system/vendor/firmware/fw_bcmdhd.bin build/nexus5-stock/wifi-firmware/
adb pull /system/etc/wifi/bcmdhd.cal build/nexus5-stock/wifi-firmware/
```

- **Polling:** every 2 ms, on the service worker. A poll reads up to 50 waiting
  frames (a whole superframe), giving CPU 0's loop a turn every 0.5 ms.
- A joined station uses the firmware's PM_FAST mode between beacons. Once an
  unconnected scan finishes, or the station has left its network for standby,
  SOS2 turns off the chip, its 32 kHz reference and the SDIO clocks. A new
  scan or connection restarts the chip and reloads its firmware. A saved
  network is rejoined after wake.
- **Not yet:** 5 GHz (the station scans channels 1 to 11), WPA3 and protected
  management frames (the firmware has neither).

## Sound

The loudspeaker plays the mix of pages and apps in mono, at a level the volume
keys step (12 of 15 at each start; the header shows it). The earpiece, the
headset jack and the microphones are not used yet. As in the stock system,
sound goes through the audio DSP (LPASS's QDSP6) and SLIMbus to the WCD9320
codec, whose class-D driver drives the speaker (`boards/nexus5/audio.c`, with
`adsp.c`, `apr.c`, `q6audio.c`, `qmi.c`, `slimbus.c` and `wcd9320.c`).

- **DSP firmware:** Android's `/system/vendor/firmware/adsp.mdt` and `adsp.b00`
  to `b12` (9.3 MB), read from the system partition, which SOS2 never writes.
  When the first app or page opens, the service worker loads it in about a second at
  0x0DC00000-0x0F000000 in the firmware hole; TrustZone checks and starts it.
  Without it, sound plays silently.
- **Start:** the DSP serves this side's channels only if the apps processor's
  SMP2P item for it (shared memory item 429, allocated under TCSR's hardware
  mutex 3) exists before it starts; its channels then wait in OPENING for this
  side to open first. The DSP manages SLIMbus; this processor is a satellite
  through its NGD (0xFE130000). The codec leaves reset on GPIO 63, takes its
  9.6 MHz master clock from the PM8941's clock divider 1 (PM8941 GPIO 15) and
  plays the stock "speaker" path.
- **Buffering:** the DSP takes 16-bit mono at 48 kHz from a ring in uncached
  RAM, in 20 ms periods, and holds 240 ms, which media playback's clock
  subtracts (`SYS_AUDIO_STATUS`'s latency) up to the last period with the streams'
  frames: the silence that follows does not hold the clock back once a stream
  has ended. The speaker and stream shut down 3 s after
  the last frame. A failure powers down what came up and is retried 10 s later, three
  times at most.

## Loader and hardware

Drivers are in `boards/nexus5`; their comments give the register sequences and
the stock sources they follow.

- **Loader:** the stock bootloader loads the kernel at 0x8000, the ramdisk at
  0x02900000 and its device tree, with RAM, the command line and the ramdisk
  filled in, at 0x02700000. It enters the kernel in SVC mode, the MMU and data
  cache off, the instruction cache and alignment checks on; the kernel turns
  alignment checks off, since the engine relies on unaligned access.
- **Memory:** 2 GiB in banks at 0 and 0x40000000. ARM32 user space
  (0x10000000-0x40000000) covers most of the first, so the kernel's own memory,
  the expanded resources and the browser's memory are below 0x10000000 or in
  the second bank. Reserved: the firmware hole (0x07B00000-0x0FF00000, with the
  splash), the USB link's buffers (0x02600000) and LG's area at the start of
  the second bank.
- **CPU:** Krait 400 (ARMv7, no LPAE or virtualization); the generic timer
  (19.2 MHz) through the QGIC2 at 0xF9000000. Krait keeps Outer Shareable
  memory out of its L1 data cache, hence TEX remap
  ([Architecture](architecture.md#memory)).
- **Early MMU:** with the MMU off nothing is execute-never, and Krait's
  speculative fetches into memory TrustZone guards bring a watchdog reset
  (`bootreason=wdog_reset` in Android's next command line). So once BSS is
  clear, `arch/arm32/boot.S` turns the MMU on with tables of the kernel alone
  (`arch/arm32/boot_cache.c`), and only then the instruction cache and branch
  prediction. The data cache is on only while the resources expand; without
  it the phone reaches its first page in 71 s instead of 27 s.
- **Other cores** (`smp.c`) start as the stock kernel starts them, through
  TrustZone's legacy SCM boot address and each core's ACC (0xF9088000 +
  n × 0x10000). With no work, Krait's SAW2 stops the core clocks during
  WFI. The secondary cores retain their execution context and local timers.
- **CPU clocks** (`cpu_clock.c`): rail voltages follow the speed bin and
  voltage class fused at 0xFC4B80B0 (this phone: bin 1, class 2).

  | When | Cores | L2 | CPU rail (PM8841 S5) |
  | --- | --- | --- | --- |
  | As the bootloader leaves them | 960 MHz (CPU 0) | 729.6 MHz | 900 mV |
  | Boot and active-process floor | 1497.6 MHz | 1036.8 MHz | 910 mV |
  | While pages work | 2265.6 MHz | 1728 MHz | 1050 mV |
  | 90 C, or no temperature | 960 MHz | 960 MHz | |
  | Empty desktop after one idle second, or standby | 300 MHz auxiliary source | 300 MHz | 775 mV |

  L2 rates above 1036.8 MHz and HFPLLs above L 104 need the logic rail
  (PM8841 S2) at SUPER_TURBO, which only the RPM sets: SOS2 votes once over
  the SMD channel `rpm_requests` (`rpm.c`; the bootloader leaves this side
  closed) and never takes the vote back. If the CPU rail does not rise, the
  cores keep 960 MHz. Pages work when they take 2 ms of user time in a 20 ms
  window; the cores go back to the floor a second after. Work that lasts 15 s
  with no touch for 3 s (a playing video) steps them down a point every 2 s
  to the floor, until a quiet second or a touch.
- **Temperature** (`thermal.c`): TSENS, one sensor per core; the cores keep the
  floor until the sensors report ready. Every 250 ms the hottest core sets a
  cap: from 80 C it falls a point (1958.4, 1728, 1574.4 MHz) to the floor; from
  90 C (the stock kernel's limit), or without a reading, to 960 MHz; below 70 C
  it rises again.
- **Display** (`display.c`): a 1080x1920 command-mode DSI panel. The
  bootloader's splash (MDP pipe RGB0, RGB888 at 0x0D200000) becomes the screen,
  with the desktop turned. The panel shows only frames it is sent: one when the
  screen has changed, at most every 16 ms, or else once a second. Between
  updates the panel holds its image. After 80 ms of inactivity SOS2 gates
  the display clock branches and stops the DSI PLL. Standby sends a black
  frame and puts the panel to sleep with DCS commands before gating the clocks.
- **GPU:** an Adreno 330 (v2, chip ID 0x03030001) at 0xFDB00000, its SMMU at
  0xFDB10000, at 320 MHz; it draws pages' WebGL and apps' OpenGL ES
  ([Nexus 5 Adreno](gpu.md#nexus-5-adreno)).
- **I2C devices**, on the QUP driver shared with the Redmi 2
  (`boards/qcom/qup_i2c.c`), their clocks and pins set up by `i2c.c`:

  | Device | Chip and address | Bus | GPIOs |
  | --- | --- | --- | --- |
  | Backlight | TI LM3630, 0x38 | BLSP2 QUP5 (0xF9967000), 100 kHz | 83, 84; enable 90 |
  | Battery | MAX17048 gauge, 0x36; BQ24192 charger, 0x6b | BLSP1 QUP1 (0xF9923000), 100 kHz | 2, 3 |
  | Touch | Synaptics S3350 (product ID PLG218), 0x70 | BLSP1 QUP2 (0xF9924000), 355 kHz | 6, 7; attention 5, reset 8 |

- **Backlight** (`backlight.c`): left lit by the bootloader. Standby clears its
  control register and drops the enable; waking restores its values.
- **Battery** (`battery.c`): for the level, both chips are only read. The
  gauge counts in half the datasheet's steps (`maxim,double-soc`); the level is
  scaled from 1.0 % (empty) to 97.0 % (full). The bootloader leaves the charger
  configured (4.352 V, 500 mA from USB, watchdog off).
- **Vibrator** (`vibrator.c`): enabled by GPIO 60, driven by a PWM on GPIO 27.
  Its supply, PM8941 L19, feeds nothing else and is switched directly over
  SPMI, not through the RPM. A tap drives it for 15 ms, then brakes for 15 ms.
- **Touch** (`touch.c`): left powered and out of reset; it speaks RMI4 and is
  read when its attention line is low. The first finger down is the pointer
  until it lifts. Standby puts the sensor to sleep.
- **PMIC** (`pmic.c`): the PM8941 and PM8841 through the SPMI arbiter's
  channel 0: the power key; the volume keys, GPIOs 2 (up) and 3 (down), low
  while held (`keys.c`); the RTC; L19; the codec's master clock; a warm restart
  through PS_HOLD, the reason in IMEM (0x77665500 asks for fastboot).
- **USB** (`usb.c`): the ChipIdea controller at 0xF9A55000, polled, set up as
  the bootloader's driver sets it up, its queue heads and buffers in uncached
  RAM at 0x02600000. A transfer is over only once its ENDPTSTAT bit is clear:
  the token is written back earlier, and a prime made in between is lost.
  In standby with no external VBUS, SOS2 suspends the PHY and gates both
  controller clocks. Cable insertion or screen wake restores the gadget.
- **Wi-Fi bus** (`sdio.c`, on the shared SD host code, `boards/qcom/sdhci.c`):
  the BCM4339 on SDCC2 (0xF98A4000, its SDHCI at 0xF98A4900), 4-bit SDIO at
  50 MHz, powered by TLMM GPIO 26, its 32 kHz sleep clock from PM8941 GPIO 16.
  The controller starts cold; each bus power or voltage change must be
  confirmed on its wrapper's power-control registers. At 400 kHz a status
  clear lands late, so commands then wait 40 µs after one.
- **Wi-Fi chip** (`bcm4339.c`), brought up as Linux's brcmfmac does. A 4339
  reads 0x4335 as its chip ID from revision 2. It gloms the frames it sends,
  whatever `bus:txglom` says: a descriptor lists the slots of the superframe
  that follows, each holding one frame.
- **Wi-Fi radio** (`wifi.c`, whose opening comment has the details): the
  firmware is FullMAC and scans, authenticates and associates itself, while
  SOS2's station (`kernel/wifi`) builds and parses 802.11 frames. So the radio
  reports the firmware's events through the station's FullMAC calls
  (`include/wifi_station.h`), as brcmfmac does with a host supplicant: scan
  results become beacons, the station's association becomes the firmware's
  join with the station's RSN element, WPA2's handshake runs in SOS2 over
  EAPOL with its keys going to the firmware, and data moves as Ethernet. The
  firmware lacks protected management frames, so the station never negotiates
  them or chooses WPA3 (`wifi_rsn_pmf` in `kernel/wifi/wifi_auth.c`).
- **eMMC** (`emmc.c`): 16 GB (15028 MiB, eMMC 4.5) on SDCC1 (0xF9824000, its
  SDHCI at 0xF9824900), 8 bits at 50 MHz, by PIO. The bootloader leaves the
  controller in legacy mode, so the card starts cold. Several sectors are one
  CMD18 (up to 256) with auto CMD12; one sector is CMD17, since a one-sector
  CMD18, never stopped, left the card sending. Userdata and system updates write up to eight sectors per CMD25.
  Boot-header commits use a single sector (CMD24). The card and controller clocks
  stop between bursts of I/O. The card stays selected and retains bus power.
- **Randomness** (`kernel/protection/jitter_entropy.c`): jitterentropy seeds an
  HMAC_DRBG. It times with the CPU's cycle counter (PMCCNTR): on the 19.2 MHz
  generic timer the collector's startup tests failed on 3 of 6 boots
  (December 6, 2026), on the cycle counter on none of 6. Its 1 MiB of noise
  memory is uncached, since the 2 MiB L2 would hold it all; a collection gets
  8 s, since standby's 300 MHz slows it.

## Battery

Measured on December 4, 2026 from the battery alone, against the kernel at
`3fbf96a`, with the same browser and firmware, the default brightness, no
Wi-Fi profile, no page open and USB data connected:

| State | At `3fbf96a` | Now |
| --- | ---: | ---: |
| Empty desktop | 490.5 mA, 1.884 W | 228.4 mA, 0.955 W |
| Screen off | 215.2 mA, 0.876 W | 149.9 mA, 0.632 W |

With USB data suspended too, standby draws about 139 mA (0.59 W), also
after opening and closing a page, reading the eMMC and scanning Wi-Fi. CPU
0's empty-desktop loop fell from 37,850 to 127 passes a second. A
measurement kernel put the BQ24192's USB input in high impedance and read
the PM8941's current ADC across the 10 mΩ battery shunt; power is that
current times the MAX17048's cell voltage.

## Not yet

- The GPU at a clock other than 320 MHz.
- Full SoC suspend. An on-device trial of TrustZone standalone collapse
  failed to return the three secondary cores to the scheduler on wake.
  In the supported standby mode CPU 0 wakes every 20 ms to poll the power key.
- The panel's sleep and wake commands in steps, rather than holding CPU 0's
  loop (about 150 ms entering standby, 120 ms leaving).
- A received frame read in one CMD53 rather than its header first.
