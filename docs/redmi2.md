# Redmi 2

Xiaomi Redmi 2 **WT88047 / MSM8916** (ARM32) with the
[lk2nd-msm8916](https://github.com/msm8916-mainline/lk2nd) loader. SOS2 runs
from RAM through `fastboot boot`, or [installed](#installing) on the phone,
where it [updates itself](#updates). Packaging never touches a phone. QEMU
does not model this hardware, so only the handset can qualify it.

## RAM-only session

```sh
make fetch && make engine # once
make redmi2               # build/redmi2-browser-ram/boot.img and boot.img.json
```

lk2nd starts whatever it receives, so copy `boot.img` to the computer
connected to the phone and check its SHA-256 against `sha256.boot_image` in
`boot.img.json` (`certutil -hashfile boot.img SHA256` on Windows). Hold Volume
Down while the phone starts to enter lk2nd's fastboot, then run
`fastboot boot boot.img` (`./fastboot.exe` in Windows Git Bash). SOS2 runs
from RAM, leaving the eMMC alone; passwords and website data last until
reboot.

1. Wait on the loading screen (Wi-Fi start-up gives up after 90 s).
2. Tap **WI-FI**, **Scan Networks**, pick a network, enter its password and
   tap **Connect**. The header shows the time once the network gives it.
3. Enter an address such as `https://example.com/` and tap **Open**.

Hold the phone sideways, top on the left; the middle key on the right is
then Home. If the CPU-jitter random generator fails its self-test, pages,
Wi-Fi and HTTPS stay unavailable.

## Wi-Fi

The native WCN3620 (Pronto v2) [driver](#loader-and-hardware) works on the
handset: start-up, scanning, joining, DHCP and browsing. Router
interoperability and long-running recovery still need qualification
([roadmap](roadmap.md)).

- Supported: open, WPA2-Personal (CCMP) and WPA3-SAE, with no silent
  downgrade, on 2.4 GHz channels 1–11. Not supported: Enterprise, OWE, TKIP,
  hidden networks, roaming. The keyboard is ASCII.
- **Scan Networks** lists up to 128 networks across pages; if more are found,
  it says **Some networks could not be listed**. The saved network has its own
  card at the top; without one, the radio stays idle until you scan.
- A network is saved only once it connects; a wrong password keeps the
  previous one. A RAM session keeps it until reboot; persistent storage, an
  installed phone's included, keeps it in `/settings/wifi`, unencrypted. Its
  page can **Show** the password or **Forget** the network.
- Failures show their reason on the Wi-Fi screen; transport, DMA or entropy
  failures need a reboot.
- Standby leaves the network and puts the firmware in idle-mode power save, as
  Linux's `wcn36xx` does; waking rejoins within a few seconds.

### Provisioning

A bootstrap profile can be built into the image. The tool asks for the
password without echo and never overwrites a file:

```sh
python3 tools/redmi2_wifi.py --ssid 'browser lab' --security wpa3-sae \
  --output "$HOME/sos2-wifi.json"
make redmi2 REDMI2_WIFI_PROFILE="$HOME/sos2-wifi.json"
```

The phone tries it only while no Wi-Fi record is saved and saves it once it
connects, so **Forget** survives a reboot. Keep it and images with it private.

## Installing

`make redmi2` (with `STORAGE=ram`, the default) also writes the installed
system to `build/redmi2-install`.
`make publish` puts it on [GitHub Pages](https://freshpsam.github.io/sos2/)
with every other device built (`PUBLISH=redmi2` publishes the phone alone).

| File | Contents |
| --- | --- |
| `flash-boot.img` | The RAM image's whole system, with `sos2.storage=installed` |
| `sos2-redmi2.update` | The same image, for the [updater](#updates) |
| `install.json` | The release, the files' sizes and SHA-256s, the commands below |

Check the SHA-256s against `install.json`, start lk2nd's fastboot and run:

```sh
fastboot flash boot flash-boot.img     # lk2nd writes it after its own 512 KiB
fastboot reboot
```

This replaces what lk2nd starts from the boot partition, such as MIUI's kernel
(flashing MIUI's `boot.img` brings it back); lk2nd and the other partitions
stay. lk2nd loads the whole image at power-on. Data goes in the 320 MiB cache
partition, which Android treats as disposable: 1 MiB unused, the
[app store](#apps), then the 259 MiB [data volume](#persistent-storage)
(`include/system_store.h`), set up at the first start whatever the partition
held. SOS2 finds `boot` and `cache` by name in a validated GPT and writes only
inside them. If the eMMC fails, the phone runs as a RAM session.

## Updates

The updater (**UPDATER** on the desktop) needs Wi-Fi and the network time. It
shows the running release (UTC build time, commit, `+` if uncommitted).

1. **CHECK FOR UPDATES** reads the app list and the release published in
   `https://freshpsam.github.io/sos2/redmi2/sos2-redmi2.update`.
2. **INSTALL SYSTEM** (**REINSTALL** for the running release) downloads the
   boot image, about 24 MB, into RAM. The kernel checks it, then writes it and
   reads it back, its first sector cleared first and written last.
3. **RESTART** starts the new release.

A failed download keeps the running release. Closing the updater does not stop
a write; a power loss during one (probably about a minute; not yet timed)
leaves lk2nd in fastboot, where flashing `flash-boot.img` finishes the job. A
RAM session or QEMU shows updates but installs nothing. Updates are not
signed: SHA-256s guard against damage, and whoever can publish to the Pages
site can install software on the phone. `make publish` refuses builds with a
Wi-Fi profile (Pages is public) or without the Wi-Fi firmware (the phone could
not update again).

## Apps

Images build in no apps. Native apps such as the calculator are packages,
`<id>.sos2app` (`include/app_store.h`). `make redmi2` writes them to
`build/apps-arm32` with an `index.txt`. `make publish` uploads them under
`apps-arm32/` on Pages. The Redmi 2 and Nexus 5 share the
[ARM32 app index](https://freshpsam.github.io/sos2/apps-arm32/index.txt).

After **CHECK FOR UPDATES** the updater lists every published or installed app.

- **INSTALL** or **UPDATE** downloads a package; the kernel checks it and its
  program and writes it into the app store. It starts at its next launch.
- **REMOVE** takes it out and deletes its files.
- A running app is neither updated nor removed; one built for another system
  ABI waits for a matching system or app update.
- The store holds ten apps, each written to the half of its slot not in use,
  so an interrupted install keeps the previous version.

## Packaging options

- `REDMI2_WIFI_FIRMWARE=folder`: `wcnss.mdt`, its `wcnss.bXX` segments and the
  board calibration `WCNSS_qcom_wlan_nv.bin`; by default this project's
  handset's, in `third_party/redmi2-firmware`. Another handset needs its own,
  never another phone's NV calibration.
- `REDMI2_WIFI_PROFILE=file`: a [bootstrap Wi-Fi profile](#provisioning).
- `REDMI2_ADRENO_FIRMWARE=folder`: firmware for the Adreno 306's
  [WebGL](gpu.md#redmi-2-adreno), by default `build/redmi2-adreno` once
  `make fetch` has filled it; empty for WebGL on the CPU.
- `REDMI2_JSC=options`: JavaScriptCore options for every page, in every
  image's and update's `sos2.jsc=` boot argument; up to 127 characters, which
  the kernel's 255 bytes of `sos2.*` arguments hold. The phone runs
  JavaScriptCore's interpreter (WebKit 2.54 turned its ARMv7 JIT off).
- `STORAGE=persistent`: builds `build/redmi2-browser/boot.img`, which keeps
  data on a [dedicated partition](#persistent-storage), and no installed
  system.

## Persistent storage

The persistent image (started with `fastboot boot`) keeps profiles on one GPT
partition, which no SOS2 tool creates. The kernel accepts only a single
partition named `sos2-data`, type GUID `0f8d5c18-7f04-4af2-98d5-937c32e075a7`,
4 KiB aligned, 2 MiB to 1 GiB, in a valid primary GPT, holding a littlefs
volume written by `build/host/mkfs`. Otherwise the boot has no storage. An
[installed](#installing) phone never looks for it: its volume follows the app
store in the cache partition, and the kernel formats it when it does not
mount. Power loss and durability are not qualified. The eMMC driver
(`boards/redmi2/emmc.c`) adopts the controller as lk2nd leaves it and moves
single 512-byte sectors by PIO, without DMA, erase or partition switches. Any
failure stops storage for the boot; writes are never retried.

## Loader and hardware

- **Loader:** lk2nd 23.1 (`third_party/lk2nd`). Images are Android boot v0:
  the kernel, the WT88047 DTB (`boards/redmi2/boot.dts`) and an
  LZMA-compressed resource ramdisk, kept below the 90 MiB of RAM lk2nd maps
  for `fastboot boot`. They ask lk2nd to move its framebuffer
  (`lk2nd.pass-simplefb=autorefresh,relocate`).
- **Devices:** FT5x06 touch; PM8916 power key, backlight, vibrator, RTC,
  restart and voltage ADC; SMB1360 charger and gauge; CPU-jitter entropy;
  WCN3620 Wi-Fi; the eMMC; an optional Adreno 306; the [loudspeaker](#sound).
  All four cores start; one that does not is skipped.
- **Keys:** Menu, Home and Back come through the touch controller below the
  display; Menu and Back are unused. Volume Up (GPIO 107) and Volume Down
  (the PM8916's RESIN) set the volume, which the header shows in place of
  the clock for 2 s.
- **Wi-Fi:** the stock
  [WT88047 kernel](https://github.com/LineageOS/android_kernel_wingtech_msm8916/tree/beb5692ed25808aebce7b57e318cf8bd33e645d8)
  (its WCNSS, prima/DXE and SCM sources) defines the board contract, and Linux
  v6.12's
  [wcn36xx driver](https://github.com/torvalds/linux/tree/v6.12/drivers/net/wireless/ath/wcn36xx)
  adds wire definitions; the stock driver wins where they differ. The firmware
  loads through the secure monitor and talks over SMEM, SMP2P and SMD, polled
  without interrupts. If it rejects a calibration upload fragment after
  accepting the first (`status=00000005`), the upload restarts once.
- **CPU clock** (`boards/redmi2/cpu_clock.c`): while pages work, the cluster
  rises from lk2nd's 800 MHz to the fastest rate the speed-bin and PVS fuses
  allow, up to 1209.6 MHz at CPR's TURBO corner. It drops back a second later,
  and to 200 MHz in standby; a wake-up whose rate the clock mux does not
  confirm stays at 200 MHz and tries again every 250 ms. Rising waits for Wi-Fi's start-up RPM votes (MX
  at SUPER_TURBO, CX at NORMAL or above), which the Wi-Fi driver keeps. From
  75 C the rate drops a step every 250 ms, rising again below 65 C; without
  readings for a second it falls to 800 MHz. Only TSENS's TM half is read,
  without waiting on its ready bit (low about one reading in 300): reading its
  SROT half, TrustZone's, restarts the phone. A step that does not take leaves
  800 MHz for the boot. Tried on the handset (speed bin 0, PVS 0: 1209.6 MHz
  at 1.25 V): every rate, five minutes under load, 43 C at most.
- **Battery** (`boards/redmi2/battery.c`, `kernel/protection/battery.c`): the
  level is counted from the battery's voltage (VPH_PWR, through the PM8916's
  ADC) as Qualcomm's voltage-mode BMS counts it, read every 30 s with the
  screen on and never in standby. The count is saved every 5 minutes; a start
  within 15 minutes of a save resumes it, and other starts settle it over the
  first 2.5 minutes. Charging shows when the SMB1360 reports USB power and a
  charge under way. Its own gauge refreshes rarely at this phone's currents
  and is unused. Apart from the [OTG boost](#usb-keyboard-and-mouse), SOS2
  only reads the SMB1360 and never resets the gauge: a reset made the level
  jump between half and near empty.

## Sound

Pages and apps play through the loudspeaker without the modem's DSP, as
mainline Linux does (`boards/redmi2/audio.c`). The loudspeaker and the volume
keys work on the handset.

- The mix plays in mono, as the stock speaker path sends one channel. The
  volume scales the samples in 15 steps of 3 dB plus silence, 12 (-9 dB) at
  each start; the codecs' gains stay at Android's 0 dB.
- A 256 ms DMA ring is kept filled up to 245 ms ahead, so a volume change is
  heard within that time. A DMA stopped for half a second, or a failed
  power-up, leaves pages silent until the next boot.
- Sound powers up with a stream's frames (about 25 ms) and down 3 s after the
  last; until then standby polls every 20 ms instead of sleeping the whole
  chip.
- Headphones are untried. Nothing senses the jack and its switch (GPIO 8)
  stays open, so the loudspeaker plays with a plug in. Microphones are unused.

## USB keyboard and mouse

A USB keyboard, a mouse, or a wireless receiver for both works through a
micro-USB OTG adapter (`boards/redmi2/usb_host.c`), one device at a time,
without hubs. A keyboard works on the handset; a mouse is untried.

- The adapter grounds the ID pin, GPIO 110, read every 50 ms. Unless a powered
  OTG cable brings VBUS, SOS2 wakes the SMB1360 from the command shutdown the
  stock DT's `shdn-after-pwroff` leaves it in, as Linux does, turns on its
  boost (limit 950 mA) and runs the ChipIdea controller as an EHCI host.
- Unplugging the adapter, or standby until the screen is back, turns it all
  off and returns the charger to any shutdown it was woken from. A boost left
  on by a restart goes off at boot; the battery icon ignores the boost's 5 V.
- After a second with no device working, the status lines say "the port has no
  power" when the PM8916 reads VBUS under 4 V, else "no device found".
- The stock DT's `fan-otg-pin` (GPIO 114), for FAN5405 boards, is left alone.
