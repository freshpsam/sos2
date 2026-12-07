# Nexus 5

Target: LG Nexus 5 (**hammerhead**, D820: Qualcomm MSM8974, four Krait 400
cores, 2 GB) with its stock bootloader (HHZ20h), unlocked. The ARM32 system runs
[installed](#installing) in the boot partition, with its data in the cache
partition, or as a RAM session from the computer (`fastboot boot`), whose data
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
  engine included, as a SORZ ramdisk (22 MB, 77 MB expanded).
- `build/nexus5/boot.img.json`: the image's addresses, sizes and hashes.
- `build/nexus5-install`: the [installed system](#installing) and its update.
- `build/apps-arm32`: the ARM32 app packages, the Redmi 2's. Images hold no apps.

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

`make nexus5` writes the installed system to `build/nexus5-install`;
`make publish` puts it on [GitHub Pages](https://freshpsam.github.io/sos2/)
with the other devices' (`PUBLISH=nexus5` publishes this one alone):

| File | Contents |
| --- | --- |
| `flash-boot.img` | The whole system, as the RAM image holds it, with `sos2.storage=installed` in its command line |
| `sos2-nexus5.update` | The same image after a 4 KiB header, for the [updater](#updates-and-apps) |
| `install.json` | The release, the files' sizes and SHA-256s, and these commands |

The image (22.9 MB) fits the 22 MiB (23.1 MB) boot partition because SOS2 keeps
English only ([Architecture](architecture.md)). First back up Android's boot
image from a RAM session over the USB link (about 4.5 s; nothing is written),
and keep a copy outside `build/`, which `make clean` deletes. Then check
`flash-boot.img`'s SHA-256 against `install.json` and flash it from the stock
bootloader's fastboot:

```sh
fastboot -s nexus5 oem stage-boot                           # in a RAM session
fastboot -s nexus5 get_staged build/nexus5-stock/boot.img   # the whole 22 MiB
fastboot flash boot flash-boot.img                          # stock bootloader
fastboot reboot
```

The phone then starts SOS2 whenever it starts. Pages', apps' and the desktop's
data live in the cache partition: 1 MiB left unused, the
[app store](redmi2.md#apps) (60 MiB) and the data volume (639 MiB of the
700 MiB; `include/system_store.h`), set up at the first start whatever the
partition held. SOS2 finds `boot` and `cache` by name in a GPT it validates and
writes only inside them; if the eMMC fails, it runs from RAM.

To return to Android, flash its boot image and format the cache, which erases
SOS2's apps and data (Android 6 mounts `/cache` as ext4 with `errors=panic`;
the stock bootloader formats it as ext4, 700 MiB):

```sh
fastboot flash boot build/nexus5-stock/boot.img
fastboot format cache
```

## Updates and apps

The installed system updates itself and its apps as the Redmi 2 does
([updates](redmi2.md#updates), [apps](redmi2.md#apps)), with the same ARM32
updater and app index (`apps-arm32/index.txt`). The updater picks this phone's
release by the board the kernel names, `lge-hammerhead`, from
`https://freshpsam.github.io/sos2/nexus5/sos2-nexus5.update`. The kernel writes
the boot image (about 23 MB) into the boot partition, first sector last, in
about a minute with the read-back. If that is cut short, the stock bootloader
stops in its fastboot: flash `flash-boot.img` there.

Tried on the phone: an update between published releases over Wi-Fi,
installing the Calculator, and the restart, after which the saved network
joined again by itself.

## USB link

While SOS2 runs, its USB port is a fastboot device (`boards/nexus5/usb.c` and
`fastboot.c`; the protocol, shared with the tablet, in `kernel/usb/fastboot.c`)
with fastboot's generic IDs (18d1:d00d) and the serial number `nexus5`:

```sh
fastboot -s nexus5 getvar all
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
OTG adapter (`boards/nexus5/usb_host.c`), one device at a time, without hubs;
not yet tried on the phone. The status lines say why one does not work (USB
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
files (about 0.3 MB, checked by the packager) from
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
- **Tried:** one WPA2-PSK router on channel 11: the key exchange, DHCP, the
  clock from the network, pages, idle minutes, standby and back.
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
- **Tried:** a YouTube music video and its ads at full video rate, the DSP
  never short of periods. The speaker was checked through the phone's bottom
  microphone, not yet by ear, over a capture path the code does not keep: the
  stock "handset-mic" path (ADC1 into decimator 6, the codec's SLIMbus TX
  port 6 on channel 134, the DSP's SLIMBUS_0_TX, an ASM read stream).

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
  0xFDB10000, at 320 MHz; pages paint, composite and draw WebGL on it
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
  CMD18, never stopped, left the card sending. The data volume writes a
  littlefs block (8 sectors) per CMD25, about 2.4 MB/s; updates still write a
  sector at a time (CMD24, about 0.5 MB/s). The card and controller clocks
  stop between bursts of I/O. The card stays selected and retains bus power.
- **Randomness** (`kernel/protection/jitter_entropy.c`): jitterentropy seeds an
  HMAC_DRBG. It times with the CPU's cycle counter (PMCCNTR): on the 19.2 MHz
  generic timer the collector's startup tests failed on 3 of 6 boots
  (December 6, 2026), on the cycle counter on none of 6. Its 1 MiB of noise
  memory is uncached, since the 2 MiB L2 would hold it all; a collection gets
  8 s, since standby's 300 MHz slows it.

## Battery benchmark

On December 4, 2026, the same Nexus 5 D820 ran the original kernel at
`3fbf96a` and the optimized kernel from RAM. Both used the same browser,
firmware and default screen brightness. The Wi-Fi profile was empty and no
user process ran during the desktop and cold standby measurements.

| State | Original battery current | Optimized battery current | Original battery power | Optimized battery power |
| --- | ---: | ---: | ---: | ---: |
| Empty desktop, USB data connected | 490.5 mA | 228.4 mA | 1.884 W | 0.955 W |
| Screen off, USB data connected | 215.2 mA | 149.9 mA | 0.876 W | 0.632 W |

With USB data suspended as well, standby averaged **138.7 mA (0.582 W)**
from a fresh boot. After opening, freezing, resuming and closing a browser
page, reading the eMMC, and scanning Wi-Fi twice, it averaged
**139.9 mA (0.590 W)** over a four-minute run. Mean discharge by minute
ranged from 139.2 to 140.9 mA. All four cores returned
on wake. The display completed fresh frames, the two scans found 16 and 13
access points, and both storage reads returned the GPT header after the
controller clocks restarted.
A 90-second repeat after the wake-recovery fixes averaged **139.3 mA
(0.592 W)** after the same storage, browser and Wi-Fi checks.

The battery supplied the phone during each run. A temporary measurement
kernel put the BQ24192 USB input into high impedance, checked its readback
and charging status, then restored the original register. The PM8941 current
ADC measured the external 10 mΩ battery shunt. At the start of each interval
the probe calibrated the ADC against its zero and 17.857 mV reference. The
ADC averaged 64 conversions per reading. Battery power is the mean of the
discharge current times the MAX17048 cell voltage from each sample.
[Hammerhead board definition](https://android.googlesource.com/kernel/msm/+/refs/heads/android-msm-hammerhead-3.4-marshmallow-mr3/arch/arm/boot/dts/msm8974-hammerhead/msm8974-hammerhead-pm.dtsi),
[Qualcomm current ADC driver](https://github.com/torvalds/linux/blob/master/drivers/iio/adc/qcom-spmi-iadc.c),
[BQ24192 datasheet](https://www.ti.com/lit/ds/symlink/bq24192.pdf).

Cell voltage under load differed between runs, averaging 3.843 V on
the original desktop and 4.180 V on the optimized desktop. A final
48-second repeat of each state on the original kernel measured 1.872 W
at 4.045 V on the desktop and 0.839 W in standby. The table and
repeat use boots where Wi-Fi was ready. The data also include a separate
`baseline-radio-blocked` boot where the original kernel failed to initialize
network randomness and disabled Wi-Fi. Two boots during the final standby
repeat also reported unavailable randomness. The repeat used the next
Wi-Fi-ready boot.

The matched connected runs used 120 seconds of standby, 72 seconds on the
desktop, then 90 seconds of standby. The averages omit the first 12 seconds
of each interval.
The USB-suspended runs logged current on the phone for 90 seconds and four
minutes. The cable remained plugged in. The probe supplied the absent-VBUS
signal to the standby driver and verified that both USB controller clocks
were off. CPU 0's empty-desktop loop fell from 37,850 to 127 passes per
second. CPU 0 spent 99.0% of the optimized interval in timed waits.

## Not yet

- The GPU at a clock other than 320 MHz.
- Full SoC suspend. An on-device trial of TrustZone standalone collapse
  failed to return the three secondary cores to the scheduler on wake.
  In the supported standby mode CPU 0 wakes every 20 ms to poll the power key.
- The panel's sleep and wake commands in steps, rather than holding CPU 0's
  loop (about 150 ms entering standby, 120 ms leaving).
- A received frame read in one CMD53 rather than its header first.
- The vibrator's buzz and the backlight's and panel's return, checked so far on
  their registers, not by hand.
