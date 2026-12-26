# Nexus 5 Wi-Fi firmware

Broadcom BCM4339 firmware and the Nexus 5's (hammerhead) calibration, as
Android 6.0.1 (M4B30Z) installs them in `/system`, copied unmodified from the
Android Open Source Project at that release's tag, `android-6.0.1_r77`:

- `fw_bcmdhd.bin`: `bcmdhd/firmware/bcm4339/fw_bcmdhd.bin` in
  `platform/hardware/broadcom/wlan` (firmware 6.37.32.RC23.34.43), installed
  as `/system/vendor/firmware/fw_bcmdhd.bin`.
- `bcmdhd.cal`: `bcmdhd.cal` in `device/lge/hammerhead` (`boardtype=0x06b6`),
  installed as `/system/etc/wifi/bcmdhd.cal`.

The firmware is a proprietary Broadcom binary, not covered by SOS2's
licenses. Both are tracked so Nexus 5 images can be rebuilt after `make
clean`. `make nexus5` packages this directory by default
(`NEXUS5_WIFI_FIRMWARE`); the packager checks that the firmware names the
BCM4339 and an SDIO build and that the calibration names the board. Without
them in the image the phone reads the same files from its own Android
system partition.

| File | SHA-256 |
| --- | --- |
| `fw_bcmdhd.bin` | `1e3c036f10166d02c20a0db1a37940a21ff5618a0317ff6248e669a02512b838` |
| `bcmdhd.cal` | `c3d22e6b99c53730d8d5c44e44fdddf7adad5fb3f638d1ec693d2b07ded0fd07` |
