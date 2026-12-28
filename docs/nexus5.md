# Nexus 5

LG's Nexus 5 (**hammerhead**, D820: MSM8974, four Krait 400 cores, 2 GB)
runs the arm32 system, [from RAM](#from-ram), which changes nothing on the
phone, or [installed](#installing) in Android's place. Its loader is the
stock bootloader (HHZ20h), unlocked; unlocking erases the phone.

What works: touch, the keys, [Wi-Fi](#wi-fi) on 2.4 and 5 GHz,
[sound](#sound), vibration, the battery level, standby, [a USB keyboard or
mouse](#usb-keyboard-and-mouse), [a link to the computer](#usb-link) and
WebGL on the [GPU](gpu.md#nexus-5-adreno). The modem, Bluetooth, NFC, GPS,
cameras, microphones, earpiece, headset jack and sensors have no driver.

Hold the phone sideways, its top on the left. There is no Home key: use
**HOME** in the top bar.

## From RAM

Hold Power and Volume Down while the phone is off to get the bootloader's
fastboot, or run `adb reboot bootloader` while Android runs. Then, on the
computer:

```sh
make engine nexus5
fastboot boot build/nexus5/boot.img
```

The desktop comes up after about 25 s. Settings, apps and files last until
the restart.

## Installing

`make nexus5` also writes the installed system to `build/nexus5-install`:
the system, `flash-boot.img`, which must fit the phone's `boot` partition of
22 MiB; an empty data volume, `userdata.img`, which the first start grows to
its partition; the update for [**UPDATE**](#updates), `sos2-nexus5.update`;
and `install.json`, with the release, the files' SHA-256s and the commands
below.

To be able to go [back to Android](#back-to-android), save its boot
partition first, from the RAM session, and keep the copy outside `build`:

```sh
fastboot -s nexus5 oem stage-boot
fastboot -s nexus5 get_staged nexus5-original-boot.img
```

Installing erases Android's apps and files. Back up what you need, compare
the images with their SHA-256s in `install.json`, and run in that folder,
with the phone in the bootloader's fastboot:

```sh
fastboot erase userdata
fastboot flash userdata userdata.img
fastboot flash boot flash-boot.img
fastboot reboot
```

The `userdata` partition then holds `/apps` and `/data`, and `cache` the
system updates that come in. If the system finds no SOS2 volume in
`userdata`, it keeps files in RAM. Leave Android's `system` partition in
place: [sound](#sound) reads its firmware there.

### Back to Android

This erases SOS2's files. In the bootloader's fastboot:

```sh
fastboot flash boot nexus5-original-boot.img
fastboot format userdata
fastboot format cache
```

## Updates

[**UPDATE**](manual.md#updates) takes releases from
`https://freshpsam.github.io/sos2/nexus5/sos2-nexus5.update` and [writes
them](architecture.md#updates) to `boot`. If the phone loses power
meanwhile, flash `flash-boot.img` again in the bootloader's fastboot.

## USB link

While SOS2 runs, the USB port is a fastboot device with the generic IDs,
18d1:d00d, and the serial number `nexus5`, by which `-s` tells it from other
fastboot devices. If the link does not start, the top bar says why.

```sh
fastboot -s nexus5 getvar all             # the release, a trial, the data volume's size
fastboot -s nexus5 reboot-bootloader      # the bootloader's fastboot
fastboot -s nexus5 reboot
```

So a new image can be started, or flashed, without touching the phone. While
an update writes the boot partition, the link neither restarts the phone nor
reads the partition. A panic keeps the link up, for restarts and, unless a
storage job was cut short, for `oem stage-boot`.

## Wi-Fi

The phone joins open and WPA2-Personal (CCMP) networks, on 5 GHz where it
can and on 2.4 GHz, channels 1–11. The chip's firmware has neither WPA3 nor
protected management frames. On 5 GHz the phone only listens, so it does not
find a hidden network there. `NEXUS5_WIFI_PROFILE` gives an image a network
to join ([how](redmi2.md#provisioning)).

The country decides which 5 GHz channels are used. The images, the published
ones too, say US. For another, build with its two capital letters, such as
`make nexus5 NEXUS5_WIFI_COUNTRY=CA`; an empty value leaves the firmware's
own.

## Sound

Pages and apps play through the loudspeaker in mono. As in the stock system,
sound goes through the audio DSP and SLIMbus to the WCD9320 codec
(`boards/nexus5/audio.c`). When the first page or app opens, the DSP's
firmware is read from Android's `system` partition
(`/system/vendor/firmware/adsp.*`), which SOS2 never writes; without it
everything plays silently. A failure is tried again after 10 s; after three
in a row sound stays off until the next start.

## USB keyboard and mouse

A keyboard, a mouse or a wireless receiver for both works through a
micro-USB OTG adapter (`boards/nexus5/usb_host.c`), one device at a time and
without hubs. If one does not work, the top bar says why; unplug the adapter
before the next try. Unless a powered adapter supplies the port, the charger
chip does. The USB link is off meanwhile. Standby turns the device off until
the screen is back.

## Loader and hardware

The drivers are in `boards/nexus5`; their comments name their sources, above
all Google's hammerhead kernel and Linux's device tree for the phone.

- **Loader:** the bootloader takes an Android boot image of version 0, with
  the device tree (`boot.dts`) after the kernel, and starts the one whose
  `qcom,msm-id` fits the phone. It leaves its splash on show, from which
  SOS2 takes over the screen.
- **CPU clocks:** 1497.6 MHz while a page or app is open; up to 2265.6 MHz
  while pages work and for a second after; 300 MHz in standby and on an
  empty desktop that has been idle for a second. They step back to
  1497.6 MHz from 80 °C on, and during work that lasts 15 s without a touch
  in the last 3 s, such as a playing video. From 90 °C on, or without a
  reading, they run at 960 MHz. The voltages follow the speed bin and
  voltage class fused into the chip; chips of other bins than this phone's
  reach at most 1958.4 MHz.
- **Screen:** the panel keeps its picture by itself. SOS2 sends it a frame
  when something has changed, at most every 16 ms, and stops its clocks in
  between.
- **Battery:** a MAX17048 gauge gives the level, scaled as in the stock
  driver from 1.0 % (empty) to 97.0 % (full). The charger, a BQ24192, keeps
  the bootloader's settings: 500 mA from USB.
- **Wi-Fi:** a BCM4339 on SDIO, run as Linux's brcmfmac runs it, with the
  firmware and calibration of Android 6.0.1
  ([UPSTREAM.md](../third_party/firmware/nexus5/UPSTREAM.md)). This firmware
  scans and joins by itself, where the other devices' radios leave the
  802.11 frames to SOS2's station. So the driver (`wifi.c`) tells the
  station what the firmware reports and turns the station's request to join
  into the firmware's; WPA2's handshake stays with the station. While
  joined, the chip sleeps between beacons. It is off in standby and when no
  network is wanted, and waking rejoins the network.
- **eMMC:** 8 bits wide at 50 MHz, by PIO, with up to 128 KiB a read and
  4 KiB a write.
- **Power**, measured from the battery with no page open and no network: the
  empty desktop draws 228 mA (0.96 W), standby 150 mA (0.63 W), and 139 mA
  (0.59 W) without USB data. To measure, put the BQ24192's USB input in high
  impedance and read the PM8941's current ADC across the battery's 10 mΩ
  shunt.

## Not yet

- The GPU at another clock than 320 MHz.
- Sleep of the whole chip in standby, where CPU 0 wakes every 20 ms to read
  the power key. In a trial of TrustZone's standalone power collapse the
  three other cores did not come back on waking.
- The panel's sleep and wake commands in steps: they hold CPU 0's loop for
  about 150 ms and 120 ms.
- A received Wi-Fi frame read in one command, not its header first.
