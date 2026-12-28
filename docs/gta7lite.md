# Galaxy Tab A7 Lite

Samsung's Galaxy Tab A7 Lite Wi-Fi (**SM-T220**, gta7litewifi; MediaTek
MT8768WT, an MT6765 to its drivers; 3 GB) runs the arm64 system, [from
RAM](#from-ram) or [installed](#installing) in Android's place.

What works: touch, the keys, [Wi-Fi](#wi-fi), [sound](#sound), the battery
level, standby, [a USB keyboard or mouse](#usb-keyboard-and-mouse) and [a
link to the computer](#usb-link). The GPU, Bluetooth, GPS, cameras,
microphones, SD card and sensors have no driver, and the tablet has no
vibrator.

Hold the tablet sideways, its top on the left. There is no Home key: use
**HOME** in the top bar.

## Before the first start

LK, Samsung's bootloader, starts only Samsung's systems until it is unlocked
and the `vbmeta` partition holds the stock image with verification disabled,
which `make gta7lite` makes. Unlocking wipes the tablet and trips Knox
permanently.

Images are written in download mode, with Ubuntu's `heimdall-flash` and
ModemManager stopped. Download mode starts

- in a RAM session, from **UPDATE**, then **DOWNLOAD MODE**;
- in any running SOS2, by `fastboot reboot bootloader` over the [USB
  link](#usb-link);
- by hand: unplug the cable, hold Volume Up and Volume Down, plug it in,
  then press Volume Up at the warning.

`heimdall download-pit --output pit.bin` leaves it without writing anything.

## From RAM

LK cannot start an image over USB, so the RAM session goes into the `boot`
partition, in place of Android's; the other partitions stay as they are.
Settings, apps and files last until the restart.

```sh
make engine gta7lite
cd build/gta7lite
heimdall flash --vbmeta ../gta7lite-install/vbmeta-disabled.img --boot boot.img
heimdall flash --boot boot.img     # once vbmeta is written, this is enough
```

`odin4 -a` takes `vbmeta-disabled.tar` and `boot.tar` instead.

## Installing

`make gta7lite` also writes the installed system to
`build/gta7lite-install`: the system, `flash-boot.img`; an empty data
volume, `userdata.img`, which the first start grows to its partition;
`vbmeta-disabled.img`; the update for [**UPDATE**](#updates),
`sos2-gta7lite.update`; and `install.json`, with the release and the files'
SHA-256s.

Installing erases Android's apps and files. Back up what you need, compare
the images with their SHA-256s in `install.json`, and run in that folder,
with the tablet in download mode:

```sh
heimdall flash --vbmeta vbmeta-disabled.img --userdata userdata.img --boot flash-boot.img
```

The `userdata` partition then holds `/apps` and `/data`, and `cache` the
system updates that come in. If the system finds no SOS2 volume in
`userdata`, it keeps files in RAM. The recovery stays Samsung's.

### Back to Android

After a RAM session Android needs only its boot image back. After an
installation it needs an empty `cache` too, and `userdata` factory-reset in
the stock recovery, which erases SOS2's files.
`third_party/firmware/gta7lite` holds both images, from firmware
T220XXSAEYE4; use the ones that match the tablet's firmware.

```sh
zstd -d third_party/firmware/gta7lite/cache.img.lz4 -o build/cache.sparse
simg2img build/cache.sparse build/cache.img
heimdall flash --boot third_party/firmware/gta7lite/boot.img --cache build/cache.img
```

## Updates

[**UPDATE**](manual.md#updates) takes releases from
`https://freshpsam.github.io/sos2/gta7lite/sos2-gta7lite.update` and [writes
them](architecture.md#updates) to `boot`. If the tablet loses power
meanwhile, flash `flash-boot.img` again in download mode.

## USB link

While SOS2 runs, the USB port is a fastboot device with the generic IDs,
18d1:d00d, so with Android's udev rules `fastboot` needs no root. If the
link does not start, the top bar says why.

```sh
fastboot getvar version-os      # the running release
fastboot flash boot flash-boot.img && fastboot reboot
fastboot reboot bootloader      # Samsung's download mode
```

`fastboot flash boot` works on the installed system only, takes only its
image and writes it as Update does, in about 41 s. It is refused during a
[trial](architecture.md#trying-a-system-update). The tablet answers again
30 s after `fastboot reboot`. A panic keeps the link up, so the tablet can
be restarted and, unless a storage job was cut short, a fixed image flashed.

## Wi-Fi

The tablet joins the same kinds of network as [the
Redmi 2](redmi2.md#wi-fi), on 2.4 GHz, channels 1–11.
`GTA7LITE_WIFI_PROFILE` gives an image a network to join
([how](redmi2.md#provisioning)).

## Sound

Pages and apps play through the two speakers, or through headphones in the
jack, which silence the speakers. Each output has a
[volume](architecture.md#audio) of its own. If the hardware fails, sound
stays off until the next start.

## USB keyboard and mouse

A keyboard, a mouse or a wireless receiver for both works in the USB-C port,
directly or through an OTG adapter, one device at a time and without hubs.
If one does not work, the top bar says why.

The port powers a device only while no charger or computer powers the
tablet, and the USB link is off meanwhile. A phone or computer that could be
either side powers the tablet. Standby turns the device off until the screen
is back.

## Loader and hardware

The drivers are in `boards/gta7lite`; their comments name their sources,
above all [Samsung's
kernel](https://github.com/gta7lite/android_kernel_samsung_mt6765).

- **Boot image:** LK takes an Android boot image of version 2. SOS2's keeps
  the stock one's load addresses, command line and device trees, of which LK
  picks and completes one. The command line's `bootopt=64S3,32N2,64N2` makes
  LK start a 64-bit kernel. The kernel starts at 0x40080000 and must end
  below Samsung's debug logs at 0x46C00000.
- **Firmware:** the touch controller's and the Wi-Fi's, from the stock
  vendor partition, are in `third_party/firmware/gta7lite`
  ([UPSTREAM.md](../third_party/firmware/gta7lite/UPSTREAM.md)). SOS2 sends
  the Novatek NT36523 its firmware at every start: the file for the panel
  that LK names, of which `touch.c` knows five.
- **Screen:** the 800×1340 framebuffer that LK leaves on show.
- **CPU clocks:** LK leaves the two clusters of four cores at 1500 and
  920 MHz. While pages work, and for a second after, they run at 2301 and
  1800 MHz, which costs about 66 mA even with idle cores. Nothing watches
  the temperature.
- **Watchdog:** LK leaves the chip's running. The kernel feeds it from the
  start on, on its error screen too.
- **Battery:** the level is counted from the voltage, as [on the
  Redmi 2](redmi2.md#loader-and-hardware). The charger, an MT6370, runs as
  LK set it up; SOS2 does not supervise charging.
- **eMMC:** the controller stays as LK set it up and moves one 512-byte
  sector at a time by PIO. SOS2 reads only the primary partition table, as
  Linux does, since the backup differs from it.
- **Wi-Fi:** the chip's connectivity subsystem with an MT6631 radio, started
  as MediaTek's WMT driver starts it and run as its gen4m driver runs it.
  Its calibration stops the desktop for about a second at every start. After
  a failure it starts again from cold, which has not been tried on the
  tablet.
- **Standby** turns off the backlight, the panel, the reads of the
  framebuffer and seven cores, and the Wi-Fi chip sleeps; it rejoins its
  network within seconds. Measured from the battery with the USB link up,
  standby draws 117.5 mA against 245 mA awake: the backlight saves 64 mA,
  the panel 36, the framebuffer's reads 15 and the cores 11.
- **Not yet:** sleep of the whole chip by the SPM, MediaTek's power manager.
  LK loads its firmware and starts the SSPM, which answers the kernel's
  suspend messages. But PSCI's CPU_SUSPEND into the SPM's suspend state
  (0x01010005), which passes through MediaTek's hypervisor, GenieZone, never
  returns, and the watchdog restarts the tablet.
