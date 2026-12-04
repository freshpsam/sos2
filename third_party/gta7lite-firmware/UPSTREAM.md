# Galaxy Tab A7 Lite stock firmware

Files from Samsung's firmware T220XXSAEYE4 (Android 14) for this project's
Galaxy Tab A7 Lite Wi-Fi (SM-T220, gta7litewifi), copied unmodified from its
AP file,
`AP_T220XXSAEYE4_T220XXSAEYE4_MQB96147632_REV00_user_low_ship_MULTI_CERT_meta_RKEY_OS14.tar.md5`,
and its HOME_CSC file,
`HOME_CSC_OXM_T220OXMAEYE4_MQB96147632_REV00_user_low_ship_MULTI_CERT.tar.md5`,
whose MD5 trailers check:

- `boot.img` and `vbmeta.img`: the AP file's `boot.img.lz4` and
  `vbmeta.img.lz4`, decompressed. SOS2's boot images take the stock header's
  load addresses and command line and its device tree table; the rest,
  Samsung's kernel and ramdisk, SOS2 leaves alone, and the whole image puts
  Android's boot partition back (docs/gta7lite.md). `vbmeta-disabled.tar` is
  `vbmeta.img` with AVB verification disabled.
- `cache.img.lz4`: the HOME_CSC file's empty cache partition, a 200 MiB
  ext4 as an lz4-compressed sparse image. SOS2's installed system takes the
  cache partition, and Android starts again only once this image is written
  back with the stock boot image (docs/gta7lite.md).
- `touch-firmware/`: the Novatek touch controller's firmware,
  `/vendor/firmware/novatek_ts_*_fw.bin`, of which the panel decides one.
- `wifi-firmware/`: the connectivity subsystem's RAM code and ROM patch and
  Wi-Fi's firmware for soc1_0 (MT6765 with the MT6631),
  `/vendor/firmware/soc1_0_*_1_1_hdr.bin` and `WIFI_RAM_CODE_soc1_0_1_1.bin`.

The vendor partition is in the AP file's `super.img.lz4`: decompressed,
unsparsed (as `simg2img` does), cut out of the super image by its
dynamic-partition metadata (as `lpunpack` does), and read as ext4
(`debugfs`).

The firmware files are proprietary MediaTek and Novatek binaries, and the
boot, vbmeta and cache images are Samsung's; none is covered by SOS2's
licenses. They are tracked so tablet images can be rebuilt after `make
clean`, and so the tablet can go back to Android. `make gta7lite` packages
this directory by default (`GTA7LITE_STOCK`, whose `touch-firmware` and
`wifi-firmware` folders are the defaults of `GTA7LITE_TOUCH_FIRMWARE` and
`GTA7LITE_WIFI_FIRMWARE`). The packager checks the boot image's header and
device trees, the vbmeta header, and each firmware file's structure.

| File | SHA-256 |
| --- | --- |
| `boot.img` | `d5bd50c2f927828e1a28c19ce5938173ac932f0aa72b71d4ef13027a2b2600a4` |
| `cache.img.lz4` | `c79a6f012497c18cb7884eb112beb2672de6bd6e5d77bf0808581b5c0997bbf7` |
| `touch-firmware/novatek_ts_ntfpc_pid721f_fw.bin` | `79fbbebb83815d5ef962f063596a3ee3b0de4ca2ede1dc0116551dfe0fdbf226` |
| `touch-firmware/novatek_ts_pid721f_fw.bin` | `79fbbebb83815d5ef962f063596a3ee3b0de4ca2ede1dc0116551dfe0fdbf226` |
| `touch-firmware/novatek_ts_pid7221_fw.bin` | `640393d4d02ff593855a85b586bb9681d2a9d9c1c514a4546f9bb02aba5f8815` |
| `touch-firmware/novatek_ts_pid7227_fw.bin` | `c15ca6460f3bb8083be5238012a88385791e0b1682fdb0d946558700ea98ce35` |
| `touch-firmware/novatek_ts_pid724a_fw.bin` | `596339a7388911c8c460dd05d0651b81cc3f615b4d4b3e490f7aa4ba0e503ee8` |
| `vbmeta.img` | `c005394a510e9a8d75c2d9b9072c7a71be753067ccd0420a9b68300457dc5146` |
| `wifi-firmware/WIFI_RAM_CODE_soc1_0_1_1.bin` | `dc3836ff4176110bee5944c647a8703e808b6c08af9ab5665de6f2b7c94bc6b0` |
| `wifi-firmware/soc1_0_patch_mcu_1_1_hdr.bin` | `3cbd7221b7d64ea338a3204c83738fc6fa3678f16378e19234e79e243e01485d` |
| `wifi-firmware/soc1_0_ram_bt_1_1_hdr.bin` | `d6766a6ae052abb8ce1de9264b8e693cf7181c44f85e4efdc1e9acb09faf64cc` |
| `wifi-firmware/soc1_0_ram_mcu_1_1_hdr.bin` | `cc9c2acd6a2c26161fee1c229c651e75c7c8f835704b53102b9501b7a7dad617` |
| `wifi-firmware/soc1_0_ram_wifi_1_1_hdr.bin` | `6bb719a09a4a17415bc370be2ad8f98a11cf5b9d6421fcd61e74125eb6999f93` |
