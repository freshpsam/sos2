# Roadmap

Open work; the other documents describe what exists.

1. **Wi-Fi.** Radio interrupts in place of polling.
2. **Storage.** The Redmi 2's and the tablet's data volumes and app stores,
   and every device's update writes, still go a sector at a time: give them
   multi-block transfers, as the Nexus 5's data volume has (updates leave the
   drivers' `write_many` unused).
3. **Compositing.** Composited fixed and overflow-scrolling elements, masks
   and blend modes.
4. **The tablet and 64-bit.** The tablet's chip asleep in standby, through
   MediaTek's power manager. WebAssembly's compilers and JavaScriptCore's
   FTL tier, which share the B3 backend: WebAssembly runs in its interpreter
   now.
5. **Updates and time.** A way back when a release fails to start (now that
   takes lk2nd's fastboot). Authenticated time and time zones.
6. **Web platform.** Fix what [web-platform-tests](wpt.md) show failing,
   area by area, and run the tests skipped now: reftests (screenshots
   compared) and testdriver tests (input through QMP). Keep IndexedDB's
   databases on disk, one copy for all of a site's pages: each page now
   keeps its own in memory. Service workers that see another process's
   updates, and navigations the network redirects matched to registrations
   again. AVIF images; on ARM32, VP8 and VP9 video and brotli's encoder,
   which the phones' boot partitions have no room for. Draw WebGL on the
   tablet's GPU, as the phones do on theirs. Popups in their opener's
   process, so that `window.open()` returns a window the opener can script:
   each opens as a page of its own now, and the call returns null. Add
   website-data controls and per-site process isolation: every page shares
   the browser profile.
7. **Sound.** Headphones on the Redmi 2 (jack detection through the
   PM8916's MBHC and the jack's switch, GPIO 8); the Nexus 5's earpiece,
   headset jack and microphones; the tablet's headphone microphone and
   buttons; volume levels kept across restarts. On the Redmi 2 and the
   tablet, run the codecs' power-up and power-down sequences (about 25-30 ms
   each) in steps instead of holding CPU 0's loop. In the browser, sound from
   more than one element at a time (a second video plays silently), and
   volume and mute that reach the half second already queued, which needs
   the audio calls to take them.
8. **Power.** The Redmi 2's CPU rail below the fused open-loop voltage (the
   stock CPR's closed loop); Wi-Fi's share in power save; the display's
   power domain; the Nexus 5's cores below their 1497.6 MHz floor while
   idle; sleep with the screen on; a temperature watch on the tablet, which
   raises its clocks without one.
9. **Speed.**
   - Cache the kernel's mutable data beyond the network stack's and the
     audio mixer's, after moving DMA buffers out of each board's BSS.
     Uncached data slows CPU 0's loop, which every device, network and file
     call waits for.
   - Let the other CPUs serve socket and file calls and wake their own
     sleeping threads, which wait for CPU 0's loop today.
   - Shorten CPU 0's long steps: a full redraw scales the whole screen at
     once (5.6 ms on the Nexus 5), and a socket call can copy for up to 3 ms.
   - Scale page frames to the panel in the display engines, not on CPU 0.
   - Composite filters, so a blurred element is not blurred again whenever
     something near it repaints.
   - Stop blending a playing video's frames with the page layers above them.
   - The first page after boot waits about 1.3 s on the Nexus 5 reading the
     saved database from the eMMC, 4 KiB a command.
   - An HTTP cache shared by pages and a bytecode cache: pages re-download
     and re-parse every script, and parsing and generating bytecode take a
     quarter of YouTube's main thread.
10. **Nexus 5.** The cores' power-down in standby (TrustZone's power
    collapse through each core's SPM); the Wi-Fi chip's own sleep in standby
    (KSO); the GPU above 320 MHz, with a temperature watch.
11. **PCs.** Secure Boot, more network cards, NVMe and AHCI and installing
    onto them, HDMI audio, and split page tables (KPTI) on CPUs that
    Meltdown affects; then a desktop made for monitors (desktop sites,
    sharper text). The 32-bit [x86](x86.md) system needs starts for PCs with
    32-bit UEFI, a loader and VESA screen for BIOS PCs, and mappings for RAM
    above 2 GiB.
12. **Remote desktop.** A viewer in a web browser (noVNC needs WebSocket
    framing, and a page the device serves, as an HTTPS page may not open a
    plain connection); an encrypted session; sound; a compressed encoding
    for photos and video; waking the device from standby.
13. **Board parity.** What one board has and another could take in software:

    | Work | On |
    | --- | --- |
    | Wi-Fi power saving while joined, as on the Nexus 5 | Redmi 2, tablet |
    | 5 GHz, which their Wi-Fi chips have | Nexus 5, tablet |
    | A USB fastboot link: the Nexus 5's ChipIdea driver, kept off in standby | Redmi 2 |
    | Fastboot's `oem stage-boot` | tablet |
    | Fastboot's `flash:boot`; restart into the bootloader from the updater, as on the tablet | Nexus 5 |
    | The command-mode panel in the display-delay estimate (its frames show at a later poll) | Nexus 5 |
    | The video scaler in SSE2, as in NEON on ARM | x64, x86 |
    | USB hubs behind the device's ports; an on-screen keyboard that stays shut beside a physical one | every device |
