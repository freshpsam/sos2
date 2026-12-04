# Galaxy Tab A7 Lite

Target: Samsung Galaxy Tab A7 Lite Wi-Fi, **SM-T220** (gta7litewifi, MediaTek
MT8768WT, 3 GB), the AArch64 system's hardware. SOS2 runs installed there,
engine included, with touch, Wi-Fi, [updates and apps](#updates-and-apps),
sound and standby; what is untried or missing is noted under each part.
Packaging only writes files on the computer; it never touches the tablet.
The drivers are in `boards/gta7lite/`; their comments give the register
sequences and the stock sources they follow.

## Building

```sh
make fetch && make ARCH=arm64 engine   # once
make gta7lite
```

| Output | Contents |
| --- | --- |
| `build/gta7lite/Image.gz`, `resources.sorz` | The kernel and its ramdisk |
| `build/gta7lite/boot.img`, `boot.tar` | The RAM session, and the same for odin4 |
| `build/gta7lite/flash-boot.img` | The installed system |
| `build/gta7lite/vbmeta-disabled.tar` | The stock `vbmeta.img` with AVB verification disabled |
| `build/gta7lite-install/` | `flash-boot.img`, `sos2-gta7lite.update` and `install.json`, for `make publish` |
| `build/apps-arm64/` | The apps as AArch64 packages, with `index.txt`; the images build in no apps |

| Variable | Default | Use |
| --- | --- | --- |
| `GTA7LITE_STOCK` | `third_party/gta7lite-firmware` | The stock `boot.img` and `vbmeta.img`, which every flash image needs |
| `GTA7LITE_TOUCH_FIRMWARE` | `GTA7LITE_STOCK/touch-firmware` | Without it, no touch, and the desktop says so |
| `GTA7LITE_WIFI_FIRMWARE` | `GTA7LITE_STOCK/wifi-firmware` | Without it, no Wi-Fi |
| `GTA7LITE_WIFI_PROFILE` | none | A network joined at boot ([provisioning](redmi2.md#provisioning)); the image then holds its key, so keep it private |
| `GTA7LITE_JSC` | none | JavaScriptCore options for pages, as `REDMI2_JSC` ([packaging options](redmi2.md#packaging-options)) |

The default folder holds firmware T220XXSAEYE4's files, taken as its
`UPSTREAM.md` says. The touch and Wi-Fi firmware come from the stock
`/vendor/firmware`: `novatek_ts_*_fw.bin` (the panel picks one as Samsung's
driver does: `novatek_ts_pid7221_fw.bin` for `nt36523bh_qunchuang_inx`),
`soc1_0_*_1_1_hdr.bin` and `WIFI_RAM_CODE_soc1_0_1_1.bin`. The packager
checks them; the ramdisk carries them under `/firmware`.

Keep the stock firmware out of the build folders. With `GTA7LITE_STOCK=`
empty, no flash images are built, and the previous build's are removed if
unchanged (older ones may remain).

## Flashing

Flashing needs the bootloader unlocked, which wipes the tablet and trips Knox
permanently, and the stock vbmeta with verification disabled
(`vbmeta-disabled.tar`), without which LK starts only Samsung's boot images.
Flash from `build/gta7lite` in download mode with Ubuntu's `heimdall-flash`,
ModemManager stopped (both tried):

```sh
heimdall flash --boot boot.img        # RAM session
heimdall flash --boot flash-boot.img  # installed system
```

Download mode starts from **UPDATER → DOWNLOAD MODE** in a RAM session, from
`fastboot reboot bootloader` ([USB link](#usb-link)), or by hand: unplug the
cable, hold Volume Up and Volume Down, plug it in, then press Volume Up at the
warning. `heimdall download-pit --output pit.bin` leaves it without writing
anything.

| Partition | Size | Use |
| --- | --- | --- |
| boot | 32 MiB | `boot.img` or `flash-boot.img` |
| cache | 200 MiB | The installed system's: 1 MiB unused, the app store (60 MiB), the data volume (139 MiB) |
| recovery | 37 MiB | Not written |

The RAM session loses its data at the next start and never touches the
cache, so it can alternate with Android. The installed system keeps its data
as on the [Redmi 2](redmi2.md#installing), setting up the cache partition at
its first start. No other partition is written, so Android's data stays, but
Android cannot start while SOS2's data is in the cache: its fstab mounts
`/cache` as ext4 with `errors=panic`, so the stock boot image alone ends at
"Can't load Android system". To go back, write the stock empty cache image
(from the HOME_CSC file) with the stock boot image; this erases SOS2's app
store and data volume:

```sh
zstd -d third_party/gta7lite-firmware/cache.img.lz4 -o build/cache.sparse.img
simg2img build/cache.sparse.img build/cache.img   # Android's sparse image tools
heimdall flash --boot third_party/gta7lite-firmware/boot.img --cache build/cache.img
```

## Updates and apps

The installed system updates itself and installs apps as the Redmi 2 does
([updates](redmi2.md#updates), [apps](redmi2.md#apps)), from
`https://freshpsam.github.io/sos2/gta7lite/sos2-gta7lite.update` and
`apps-arm64/index.txt`; a RAM session installs nothing. **INSTALL SYSTEM**
writes the boot image as `fastboot flash boot` does. The update file pads the
image with zeros to whole 2 KiB pages, since Samsung's trailer ends 16 bytes
into one; the kernel finds the image's end from its own header. `make
publish` publishes each device built and keeps the others' files; `make
publish PUBLISH=gta7lite` publishes the tablet alone.

## USB link

While SOS2 runs, its USB port is a fastboot device: the MUSB controller,
polled, at high speed with one bulk endpoint each way (`usb.c`, `fastboot.c`
and `kernel/usb/fastboot.c`). It has fastboot's generic IDs, 18d1:d00d, which
Android's udev rules give the desktop user, so `fastboot` needs no root. The
host sees it once the desktop runs; a port that failed to start says why in
the status lines.

```sh
fastboot getvar version-os      # the running release
fastboot flash boot flash-boot.img && fastboot reboot
fastboot getvar version-os      # waits for the new system
fastboot reboot bootloader      # Samsung's download mode
```

`fastboot flash boot` takes only the installed system's image, checked as
`tools/package_gta7lite.py` builds it, and writes it as the
[updater](redmi2.md#updates) does. A flash takes about 41 s; the tablet
answers again 30 s after `fastboot reboot`, and download mode comes up 7 s
after `fastboot reboot bootloader`. A panic keeps the link up, so the tablet
can be restarted and, unless a storage job was cut short, a fixed image
flashed.

## USB keyboard and mouse

A USB keyboard, a mouse, or a wireless receiver for both works in the USB-C
port, directly or through an OTG adapter (untried on the tablet): one device
at a time, without hubs. The status lines say why one does not work (USB
DEVICE UNAVAILABLE).

The MT6370's Type-C controller sets the port's roles (`typec.c`). While a
charger or computer powers the tablet, the port stays the sink LK left;
otherwise it toggles, checking every 50 ms. A sink it finds gets 150 ms to
become the source instead (Try.SNK, the stock DT's try-sink role), so that a
computer or phone that can be either powers the tablet. One that stays a
sink gets VBUS from the MT6370's boost and the MUSB controller as its host
(`usb_host.c`), taken from the fastboot link until it is unplugged. Standby
holds the port a sink without VBUS. The stock DT's vendor VBUS switch
(`hq, vbus_ctrl`, GPIO 171), whose driver Samsung's sources leave out, stays
as LK set it.

## Loader and hardware

- **Boot image:** Android header v2, with the stock header's load addresses,
  command line and device tree table, which LK completes. It holds the
  gzip-compressed kernel, the resources (engine included) as a SORZ ramdisk
  that the kernel expands at boot, and Samsung's `SEANDROIDENFORCE` trailer:
  about 27 MB, which the packager keeps within the 32 MiB boot partition.
  LK loads the kernel at 0x40080000 (it must end below Samsung's
  debug logs at 0x46C00000), the device tree at 0x47880000 and the ramdisk
  at 0x51B00000. The command line must keep `bootopt=64S3,32N2,64N2`, LK's
  switch for a 64-bit kernel. LK ends its own command line with the image's,
  whose `sos2.*` arguments the kernel picks out (`kernel/fdt.c`); the
  installed system's adds `sos2.storage=installed`.
- **Display:** LK's framebuffer, still scanning out, named with the panel's
  driver in `/chosen/atag,videolfb`: 800×1340 ARGB8888, alpha opaque. The
  desktop is drawn turned: hold the tablet sideways, its top on the left.
- **CPUs:** eight Cortex-A53 cores in two clusters, started through PSCI
  under GenieZone, MediaTek's hypervisor, which passes PSCI and SiP calls to
  the ATF. The architected timer's interrupt comes through the GICv3 at
  0x0C000000 (redistributors from 0x0C100000). Restart is PSCI's system
  reset; download mode first needs Samsung's "reboot download" reason in the
  boot-params buffer LK names in `/chosen/ram_console` (`board.c`).
- **CPU clocks** (`cpu_clock.c`): LK leaves the clusters at 1500 and
  920 MHz. Once pages use a tenth of a CPU over 20 ms, they rise to the
  2.3 GHz bin's 2301 and 1800 MHz; a second below that, or standby, lowers
  them again. The top point costs about 66 mA even idle. There is no thermal
  throttling.
- **Watchdog:** TOPRGU's, which LK leaves running. The kernel feeds it from
  boot on, its error screen included.
- **Touch** (`touch.c`): the panel's Novatek NT36523 on SPI1, its firmware
  sent at every boot. One 108-byte report is read per rising edge of its
  interrupt line (GPIO 10), latched in EINT 10 and polled. The first finger
  down is the pointer.
- **Keys** (`keys.c`): there is no Home or Back key; the top bar's **HOME**
  and **BACK** stand in. Volume Up is the keypad's KPCOL0 (GPIO 93), Volume
  Down the MT6357's home key. They step the volume of the output in use,
  repeating after half a second when held. The header shows the level for
  2 s as a bar: white for the speakers, green for headphones.
- **PMIC and battery** (`pmic.c`): the MT6357, through the PMIC wrapper LK
  leaves running. Its RTC, which Android keeps in UTC, is the clock; its
  power key toggles standby. The battery level is counted from BATADC's
  voltage as on the Redmi 2 (`kernel/protection/battery.c`), with the stock
  gauge's 25 C open-circuit voltages, 4600 mAh and 0.29 ohm: unlike the stock
  DT's new-cell 5064 mAh and 0.21 ohm, these held new and worn cells within
  1-4 points on average in simulations. The icon also shows a charger and
  whether the MT6370 charges.
- **MT6370** (`mt6370.c`, at 0x34 on I2C5): its backlight follows the
  panel's own PWM brightness. Its charger runs as LK set it up; the kernel
  does not supervise charging.
- **Randomness:** CPU-jitter entropy seeds an HMAC_DRBG, as on the phones
  (`kernel/protection/jitter_entropy.c`); a collection takes about 55 ms per
  32 bytes.
- **Storage** (`emmc.c`): the eMMC on MSDC0, in PIO, with LK's clock, bus and
  timing; the card answers at RCA 1. Only the primary GPT is read, as Linux
  does, since the backup differs (`kernel/protection/disk_partition.c`).
- **Wi-Fi** (`connsys.c`, `wifi_radio.c`): the connectivity subsystem and its
  MT6631 radio chip, started as MediaTek's WMT driver starts them; Wi-Fi
  then runs as the gen4m driver runs it: 2.4 GHz channels 1-11, CCMP in
  hardware. The subsystem's memory (4.25 MiB at 0xBF000000) and Wi-Fi's DMA
  pool (3 MiB at 0xBE000000) stay out of every allocation. BTIF takes 16
  bytes at a time, 100 us apart, and each command waits 20 ms after the
  ROM's last answer; sent faster, the ROM loses bytes or stays out of its
  patch mode. The subsystem starts once per boot, so a failure lasts until a
  restart. Tried with one WPA2-PSK router; open and WPA3 networks are
  untried.
- **Sound** (`audio.c`): the two speakers, played as the stock kernel plays
  music, from a 144 ms ring in the audio front end's SRAM through the
  MT6357's codec and two Awinic AW87359 amplifiers (0x58 and 0x59 on I2C3),
  set to the stock `aw87xxx_acf.bin`'s Music profile. Headphones in the jack,
  checked every 100 ms, turn the amplifiers off; they are untried. Each start
  sets the speakers to 12 of 15 volume steps (-9 dB) and headphones to 7
  (-24 dB). The output powers up in about 30 ms and down 3 s after the last
  frame; a volume change is heard within 133 ms.
- **Standby:** the backlight goes off. The panel sleeps with its supplies
  on, so it wakes without its init table, and the overlay engines stop
  reading the framebuffer (`display.c`). The other seven cores power down
  through PSCI's CPU_OFF, then the ATF's SiP calls, since CPU_OFF alone
  leaves a core powered, which CPU_ON then cannot restart (`cpu_power.c`).
  Wi-Fi leaves its network and the chip sleeps in its firmware (gen4m's FW
  own); at the wake it rejoins within seconds. Measured from the battery
  alone with the USB link up, standby draws 117.5 mA against 245 mA awake:
  the backlight saves 64 mA, the panel 36, the overlay reads 15 and the
  cores 11. Stopping the DSI link would save about 6 mA more.
- **No vibrator:** the stock vendor partition has no vibrator HAL, and
  pulses of the PMIC's VIBR supply, named in MediaTek's reference device
  tree, are not felt.
- **Not yet:** internet time (untried), and whole-chip sleep through the
  SPM, MediaTek's power manager. LK loads the SPM's firmware for the
  tablet's LPDDR3-1866 and starts the SSPM, which answers the kernel's
  suspend messages, but PSCI's CPU_SUSPEND into the SPM's suspend state
  (0x01010005), through GenieZone, never returned, and the watchdog
  restarted the tablet. The ATF logs to RAM at 0xBFF30000 (LK's
  atf-log-reserved), but clears the log when it starts.
