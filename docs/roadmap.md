# Roadmap

Open work; the other documents describe what exists.

1. **Handset qualification.** Browse complex sites (forms, scrolling,
   several pages, **Close** recovery, memory pressure, long sessions).
   Measure startup and page-load times. Check multicore behavior and battery
   readings, which QEMU cannot model. Qualify the
   [installed system](redmi2.md#installing): eMMC handoff, data volume,
   update writes and restart.
2. **Wi-Fi security and recovery.** Test WPA2, SAE, protected management
   frames, key renewal, wrong passwords and reconnecting across routers.
   Then add radio interrupts.
3. **Storage.** Validate power loss and durability of the installed
   systems' eMMC data. The Redmi 2's and the tablet's data volumes and app
   stores, and every device's update writes, still go a sector at a time:
   give them multi-block transfers, as the Nexus 5's driver has (updates
   leave the drivers' `write_many` unused).
4. **Compositing and GPU drawing.** In the CPU compositor: composited fixed
   and overflow-scrolling elements, masks and blend modes. In the GPU
   compositor: damage tracking and worker-thread tiles. With virgl: fewer
   device requests per frame. Measure the power use of
   [WebGL on the Redmi 2's Adreno 306](gpu.md#redmi-2-adreno). On the
   Nexus 5, play video on GPU pages through the video presenter, as on the
   CPU: reading the page's frames back loses 9% of the video's frames
   ([GPU rasterization](gpu.md#gpu-rasterization)).
5. **A 64-bit device.** The AArch64 system runs on the
   [Galaxy Tab A7 Lite](gta7lite.md); the Redmi 2 cannot leave 32-bit mode.
   Next: the tablet's chip asleep in standby, through MediaTek's power
   manager; WebAssembly and, with it, JavaScriptCore's FTL tier, whose B3
   backend WebKit builds only with WebAssembly.
6. **Updates and time.** A way back when a release fails to start (now that
   takes lk2nd's fastboot). Authenticated time and time zones.
7. **Web platform.** Fix what [web-platform-tests](wpt.md) show failing,
   area by area, and run the tests skipped now: HTTPS (SOS2 trusting WPT's
   test authority in test runs), reftests (screenshots compared) and
   testdriver tests (input through QMP). Add WebSocket (live chat, scores
   and feeds fail to connect), IndexedDB, service workers, Cache Storage,
   downloads, media files outside Media Source Extensions, more codecs (VP9,
   Opus), Web Audio and other web APIs. Draw WebGL on the tablet's GPU, not
   its CPU, as the phones do on theirs. Add website-data controls and
   per-site process isolation: every page shares the browser profile.
8. **Sound.** Headphones on the Redmi 2 (jack detection through the
   PM8916's MBHC and the jack's switch, GPIO 8); the Nexus 5's earpiece,
   headset jack and microphones; the microphone and buttons of the tablet's
   headphones; volume levels kept across restarts on every device. On the
   Redmi 2 and the tablet, run the codecs' power-up and power-down sequences
   (about 25-30 ms each) in steps instead of holding CPU 0's loop. In the
   browser, sound from more than one element at a time (a second video plays
   silently), and volume and mute that reach the half second already
   queued, which needs `SYS_AUDIO` to take them.
9. **Power.** The Redmi 2's CPU rail below the fused open-loop voltage (the
   stock CPR's closed loop); Wi-Fi's share in power save; the display's
   power domain; the Nexus 5's cores below their 1497.6 MHz floor while
   idle; sleep with the screen on; a temperature watch on the tablet, which
   raises its clocks without one.
10. **Speed.**
    - Cache the kernel's mutable data beyond the network stack's and the
      audio mixer's, after moving DMA buffers out of each board's BSS.
      Uncached data slows CPU 0's loop, which every device, network and
      file call waits for.
    - Let the other CPUs serve socket and file calls and wake their own
      sleeping threads, which wait for CPU 0's loop today.
    - Shorten CPU 0's long steps, which those calls wait behind: a full redraw
      scales the whole screen at once (5.6 ms on the Nexus 5), and a socket
      call can copy for up to 3 ms.
    - Scale page frames to the panel in the display engines, not on CPU 0.
    - Composite filters, so a blurred element is not blurred again whenever
      something near it repaints.
    - A playing video's frames are still blended with the page layers above
      them.
    - The first page after boot waits about 1.3 s on the Nexus 5 reading the
      durable database from the eMMC, 4 KiB a command.
    - Add an HTTP cache shared by pages and a bytecode cache: pages
      re-download and re-parse every script, and parsing and generating
      bytecode take a quarter of YouTube's main thread.
11. **Nexus 5.** The [Nexus 5](nexus5.md) runs installed or from RAM. Next:
    the cores' power-down in standby (TrustZone's power collapse through
    each core's SPM); Wi-Fi speed, not measured since the driver began
    reading glommed frames; the Wi-Fi chip's own sleep in standby (KSO),
    once the phone's standby current can be measured; the GPU above
    320 MHz, with a temperature watch.
12. **PCs.** The [x64](x64.md) system is ready for real PCs but not yet
    tried on one ([Real PCs](x64.md#real-pcs)). Next: trying it; then
    Secure Boot, more network cards, NVMe and AHCI and installing onto them,
    HDMI audio, and split page tables (KPTI) on CPUs that Meltdown affects;
    then a desktop made for monitors (desktop sites, sharper text). The
    32-bit [x86](x86.md) system needs starts for PCs with 32-bit UEFI, a
    loader and VESA screen for BIOS PCs (its BIOS start, for v86, sets only
    emulators' Bochs display), and mappings for RAM above 2 GiB.
13. **Remote desktop.** The [VNC server](architecture.md#remote-desktop)
    and its [FTP server](architecture.md#file-transfer) have run only in
    QEMU, against test clients (and curl): try them on the devices over
    Wi-Fi and with the usual viewers (TigerVNC, Remmina) and FTP clients
    (FileZilla, the file managers'). Then a viewer in a
    web browser (noVNC needs WebSocket framing, and a page the device
    serves, as an HTTPS page may not open a plain connection); an encrypted
    session; sound; a compressed encoding for photos and video; waking the
    device from standby.
14. **Board parity.** What one board has and another could take in software:
    | Work | On |
    | --- | --- |
    | Wi-Fi power saving while joined, as on the Nexus 5 | Redmi 2, tablet |
    | 5 GHz, which their Wi-Fi chips have | Nexus 5, tablet |
    | A USB fastboot link: the Nexus 5's ChipIdea driver, kept off in standby | Redmi 2 |
    | Fastboot's `oem stage-boot` | tablet |
    | Fastboot's `flash:boot`; restart into the bootloader from the updater, as on the tablet | Nexus 5 |
    | The command-mode panel in the display-delay estimate (its frames show at a later poll) | Nexus 5 |
    | The video scaler in SSE2, as in NEON on ARM | x64, x86 |
    | virgl tried, as on the ARM machines | x64, x86 |
    | USB keyboards and mice tried (so far a keyboard on the Redmi 2, and QEMU's PC) | Nexus 5, tablet |
    | USB hubs behind the device's ports; an on-screen keyboard that stays shut beside a physical one | every device |
