# Redmi 2

Xiaomi's Redmi 2 (**WT88047**, MSM8916) runs the arm32 system, from RAM,
which changes nothing on the phone, or [installed](#installing) in Android's
place. Its loader is [lk2nd](https://github.com/msm8916-mainline/lk2nd),
which must be in the phone's `boot` partition first; `third_party/lk2nd`
holds the release in use, 23.1.

What works: touch, the keys, [Wi-Fi](#wi-fi), [sound](#sound), vibration,
the battery level, standby, [a USB keyboard or
mouse](#usb-keyboard-and-mouse) and WebGL on the
[GPU](gpu.md#redmi-2-adreno). The modem, Bluetooth, GPS, cameras,
microphones, headphone jack, SD card and sensors have no driver.

Hold the phone sideways, its top on the left. The middle key, then on the
right, is Home; Menu and Back do nothing.

## From RAM

Hold Volume Down while the phone starts to get lk2nd's fastboot, and run on
the computer:

```sh
make engine redmi2
fastboot boot build/redmi2/boot.img
```

The desktop comes up after about 36 s; Wi-Fi may hold it up for at most
90 s. Settings, apps and files last until the restart. lk2nd starts whatever
it receives: if the image went to another computer first, compare its
SHA-256 there with the one `make` printed (`sha256sum boot.img`, on Windows
`certutil -hashfile boot.img SHA256`).

## Installing

`make redmi2` also writes the installed system to `build/redmi2-install`:

| File | |
| --- | --- |
| `flash-boot.img` | The system |
| `userdata.img` | An empty volume of 2 MiB, which the first start grows to its partition |
| `sos2-redmi2.update` | The system for [Update](#updates) |
| `install.json` | The release, the files' sizes and SHA-256s, and the commands below |

Installing erases Android's apps and files. Back up what you need, compare
the images with their SHA-256s in `install.json`, and run in that folder,
with the phone in lk2nd's fastboot (the stock bootloader's would write over
lk2nd):

```sh
fastboot erase userdata
fastboot flash userdata userdata.img
fastboot flash boot flash-boot.img     # lk2nd writes it after its own 512 KiB
fastboot reboot
```

The `userdata` partition then holds `/apps` and `/data`, and `cache` the
system updates that come in. If the system finds no SOS2 volume in
`userdata`, it keeps files in RAM.

### Persistent storage

`make redmi2 STORAGE=persistent` builds only
`build/redmi2/boot-persistent.img`, which starts with `fastboot boot` as
above but keeps files on a partition of its own. No SOS2 tool creates that
partition. It must be the only one named `sos2-data` and the only one of
type `0f8d5c18-7f04-4af2-98d5-937c32e075a7`, without attributes, 4 KiB
aligned and at least 2 MiB, in a valid GPT. It holds an image made with
`build/host/mkfs --userdata NEW_IMAGE SIZE_MIB`, which SOS2 grows to the
partition.

## Updates

[**UPDATE**](manual.md#updates) takes releases from
`https://freshpsam.github.io/sos2/redmi2/sos2-redmi2.update` and [writes
them](architecture.md#updates) to `boot`. If the phone loses power
meanwhile, lk2nd stays in fastboot: flash `flash-boot.img` again.

## Wi-Fi

The phone joins open, WPA2-Personal (CCMP) and WPA3-SAE networks on 2.4 GHz,
channels 1–11. Enterprise, OWE and TKIP networks, hidden ones and roaming
are not supported.

The images, the published ones too, carry the firmware and the calibration
of this project's phone. Another phone needs its own, never another's
calibration: copy the files from it as
[UPSTREAM.md](../third_party/firmware/redmi2/UPSTREAM.md) says and build
with `REDMI2_WIFI_FIRMWARE=folder`.

### Provisioning

An image can carry a network to join:

```sh
python3 -m tools.package.wifi --ssid 'browser lab' --security wpa3-sae \
  --output "$HOME/sos2-wifi"
make redmi2 REDMI2_WIFI_PROFILE="$HOME/sos2-wifi"
```

The tool asks for the password and never overwrites a file. SOS2 tries this
network until it has stored one, and stores it once it has connected; after
**FORGET** it does not come back. The file and the images hold the network's
key: keep them private.

## Sound

Pages and apps play through the loudspeaker in mono, as mainline Linux
drives it without the modem's DSP (`boards/redmi2/audio.c`). A change of the
[volume](architecture.md#audio) is heard within a quarter of a second, once
the frames already sent have played. Nothing senses the headphone jack, so
the loudspeaker plays on with a plug in. If the hardware fails, sound stays
off until the next start.

## USB keyboard and mouse

A keyboard, a mouse or a wireless receiver for both works through a
micro-USB OTG adapter (`boards/redmi2/usb_host.c`), one device at a time and
without hubs. If none works, the top bar says why after a second.

The adapter grounds the ID pin, GPIO 110. Unless a powered adapter supplies
the port, SOS2 wakes the charger chip, an SMB1360, and turns on its 5 V
boost, limited to 950 mA. Standby turns the device off until the screen is
back. Boards with a FAN5405 charger, for which the stock device tree has
`fan-otg-pin` (GPIO 114), would need a driver for it.

## Loader and hardware

The drivers are in `boards/redmi2`; their comments name their sources.

- **Loader:** lk2nd starts an Android boot image of version 0, with the
  device tree after the kernel. In SOS2's (`boards/redmi2/boot.dts`) it
  fills in the memory and the display's framebuffer, which the command line
  has it move away from the ramdisk
  (`lk2nd.pass-simplefb=autorefresh,relocate`).
- **CPU clock:** lk2nd leaves the four cores at 800 MHz. While pages work,
  and for a second after, they run at the highest rate the chip's fuses
  allow, up to 1209.6 MHz; in standby at 200 MHz. From 75 °C the rate falls
  a step every 250 ms, down to 800 MHz, and below 65 °C it rises again.
  Reading the SROT half of the temperature sensors' registers, which belongs
  to TrustZone, restarts the phone.
- **Battery:** the level is counted from the voltage, as Qualcomm's
  voltage-mode BMS does (`kernel/desktop/battery.c`), read every 30 s while
  the screen is on. A start within 15 minutes takes up the last count, saved
  every 5; any other settles over 2.5 minutes. The SMB1360 says whether the
  phone charges. Its own gauge hardly refreshes at this phone's currents,
  and a reset made it jump between half and near empty, so SOS2 leaves it
  alone.
- **Wi-Fi:** a WCN3620 (Pronto v2). The secure monitor loads its firmware,
  which then talks over shared memory (SMEM, SMP2P and SMD), polled. The
  [stock WT88047
  kernel](https://github.com/LineageOS/android_kernel_wingtech_msm8916/tree/beb5692ed25808aebce7b57e318cf8bd33e645d8)
  (its WCNSS, prima, DXE and SCM sources) defines how; the message layouts are
  Linux's
  [wcn36xx](https://github.com/torvalds/linux/tree/v6.12/drivers/net/wireless/ath/wcn36xx),
  and where the two differ the stock driver is right. If the firmware refuses
  a piece of the calibration after the first (`status=00000005`), the upload
  starts over once. In standby the firmware is in idle-mode power save; waking
  rejoins the network within a few seconds.
- **eMMC:** the controller stays as lk2nd set it up and moves one 512-byte
  sector at a time by PIO. A failure stops storage until the next start, and
  no write is tried twice.
- **Standby:** the display, the touch controller, Wi-Fi, the GPU and the
  other cores go off, and the whole chip sleeps 10 s at a time; the power
  key wakes it at once. Standby draws 6.0 mA, about two weeks on the
  battery.
