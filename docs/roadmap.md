# Roadmap

What is planned or missing; the other documents describe what exists. More
that a single device lacks stands in its own document:
[Nexus 5](nexus5.md#not-yet),
[Galaxy Tab A7 Lite](gta7lite.md#loader-and-hardware),
[x64](x64.md#not-yet).

- **Web platform.** What the [Web Platform Tests](wpt.md) show failing, area
  by area, and the tests left out: reftests (screenshots compared) and
  testdriver tests (input through QMP). IndexedDB on disk, shared by a
  site's pages: each page has databases of its own, in memory. Service
  workers that see what another page's process updates or removes. A screen
  to see and delete websites' data. Per-site process isolation: all pages
  share one profile. On arm32, within the Nexus 5's 22 MiB boot partition,
  AVIF images, VP8 and VP9 video, brotli's encoder and the HRTF panner's
  data.
- **JavaScript.** On arm64 and x64, JavaScriptCore's FTL tier and
  WebAssembly's compilers, which share the B3 backend; until then
  WebAssembly runs in its interpreter. On arm32, the JIT by default: it is
  built and agrees with the interpreter on WebKit's stress tests in QEMU,
  but stays off until it has run on the phones. A bytecode cache, and an
  HTTP cache shared by pages: each page downloads and parses every script
  again, and parsing and generating bytecode take a quarter of YouTube's
  main thread.
- **Drawing.** Layers of their own for fixed and scrolling elements, masks,
  blend modes and filters, which are painted into their page: a blurred
  element is blurred again whenever something near it repaints. Backdrop
  filters, which are not drawn at all. A playing video whose frames need no
  blending with the layers above it. WebGL on PCs' Intel GPUs, which draw
  apps' OpenGL ES already, and any drawing by the tablet's GPU.
- **CPU 0's loop**, which every device, network and file call waits for. On
  ARM, cache the rest of the kernel's mutable data, once each board's DMA
  buffers are out of it. Let the other CPUs serve socket and file calls, and
  an idle one wake by itself when a thread's sleep ends. Draw a full redraw
  in bands, as a page's frames are, not the whole screen in one step. Take
  the Wi-Fi radios' interrupts in place of polling them.
- **Storage.** Several sectors a command on the Redmi 2's and the tablet's
  eMMC, which take one each. On every device, reads of more than one 4 KiB
  block a command: the first page after a start waits about 1.3 s on the
  Nexus 5 for the browser's saved database.
- **Updates and time.** A way back when an installed release does not start,
  other than flashing from a computer: only a
  [trial](architecture.md#trying-a-system-update) goes back by itself.
  Authenticated time, and time zones.
- **Sound.** Headphones on the Redmi 2 (jack detection through the PM8916's
  MBHC, and the jack's switch, GPIO 8). The Nexus 5's earpiece, headset jack
  and microphones. The microphone and buttons of a headset on the tablet.
  Volume levels kept across restarts. On the Redmi 2 and the tablet, the
  codecs' power-up and power-down (about 25-30 ms each) in steps that do not
  hold CPU 0's loop.
- **Power.** The Redmi 2's CPU rail below the fused open-loop voltage (the
  stock CPR's closed loop), and its display's power domain off in standby.
  The Nexus 5's cores below 1497.6 MHz while open pages idle, and its Wi-Fi
  chip asleep in standby (KSO). Idle cores powered down while the screen is
  on. A temperature watch on the tablet, which raises its clocks without
  one.
- **Remote desktop.** A viewer in a web browser: noVNC needs WebSocket
  framing and a page that the device itself serves, as an HTTPS page may not
  open a plain connection. An encrypted session. Sound and the clipboard.
  Streaming video encoding. Waking the device from standby.

What one board has and another could take in software:

| Work | On |
| --- | --- |
| Wi-Fi power saving while joined, as on the Nexus 5 | Redmi 2, tablet |
| 5 GHz Wi-Fi | tablet |
| A USB fastboot link: the Nexus 5's ChipIdea driver, kept off in standby | Redmi 2 |
| `fastboot oem stage-boot` | tablet |
| `fastboot flash boot`; a restart into the bootloader from Update, as on the tablet | Nexus 5 |
| The panel's own transfer counted in the time a frame takes to show, by which video runs ahead of its sound | Nexus 5 |
| The video scaler in SSE2, as in NEON on ARM | x64, x86 |
| USB hubs; a touch keyboard that stays shut beside a physical one | every device |
