# Architecture

SOS2 is a native kernel with the desktop and drivers built in, built for one
architecture at a time: ARM32 (QEMU, the [Redmi 2](redmi2.md), the
[Nexus 5](nexus5.md)), AArch64 (QEMU, the [Galaxy Tab A7 Lite](gta7lite.md)),
[x64](x64.md) (QEMU's microvm, and PCs, so far only QEMU's) or 32-bit
[x86](x86.md) (the v86 emulator). Apps are web pages, plus [native apps](#native-apps). The system's
own programs are the engine, `/bin/sos2-browser`, one process per open page, the
[updater](#updates), `/bin/sos2-updater`, and Filer, the file explorer and text
editor, `/bin/sos2-filer`.

## Processes and CPUs

- Each page or app is a static ELF process in its own address space, with up
  to 544 MiB (1 GiB on 64-bit systems) and 64 threads, within free RAM. The
  kernel preempts user code every 5 ms. A fault ends only that process, and
  **Close** reclaims even a hung page.
- Up to four CPUs run on ARM32, eight on the others. CPU 0 owns the desktop,
  the drivers, the network and the files. Every other CPU runs page and app
  threads by itself: it takes its next thread from the scheduler, runs it,
  and handles what that thread asks that concerns only the thread and its
  process (`process_slice_end` in `kernel/protection/process.c`): the first
  touch of a page, new mappings, locks and waits, sleeps, clocks and thread
  information. The thread then runs on, on the same CPU, to the end of its
  5 ms: its timer keeps running through such a call, and its floating-point
  registers stay in the CPU until the thread leaves it. Calls for a device, the network, a file or the desktop wait for
  CPU 0, which takes them between its loop's steps. With no other CPU, CPU 0
  runs the threads too, a slice per loop turn.
- One lock holds the scheduler's state, one the page pool, and two each
  process's memory: its ranges and its table entries
  (`include/spinlock.h`). The kernel runs with interrupts off and never
  waits while it holds one. A kernel fault or panic on another CPU, which
  then never lets go of its locks, stops the system on CPU 0's error
  screen.
- Several threads of one page run at once. Only unmapping, protecting or
  discarding memory and suspending a thread pause a page's other threads:
  CPU 0 does these once none of them is on a CPU.
- When the desktop, scheduler and service worker have no work, CPU 0 waits
  for up to 8 ms between input polls. Earlier thread deadlines and network
  polls shorten the wait. A frame that still has pixels to compose gets
  another turn immediately.
- The Redmi 2 starts its secondary cores as the vendor kernel does, and skips
  a core that misses a bounded wait.
- A page with under 64 MiB left, of its quota or of free RAM, has WebKit drop
  its caches, decoded images and compiled code and collect garbage
  (`programs/browser/web_main.cpp`). A page that touches memory when none is
  left stops. So with under 64 MiB of RAM free, the
  kernel parks the web page shown least recently, silent ones first, never
  the one on screen or an app (`kernel/protection/page_host.c`). Its process
  ends; its card stays on the desktop, darker, and reloads the page when opened.
- When the last page closes, free memory must be back at its post-boot
  baseline, or the kernel panics.

## Memory

- Page permissions protect kernel and device memory and keep code read-only.
  Writable memory is never executable, except in the 64-bit engine's 64 MiB
  JIT window, which only page processes may map (ARM32 and x86 pages run
  JavaScriptCore's interpreter). Stacks have guard pages, and kernel faults
  run on stacks of their own. System calls validate every user buffer, and
  devices never DMA into user memory. 64-bit user space lies above 4 GiB.
- On ARM, user memory and the kernel's code, constants and private data are
  write-back and inner shareable, as Linux sets them up (ARM32 through TEX
  remap, `include/arm_cache.h`), and the MMU walks cached translation tables.
  The kernel's other mutable data is uncached, since devices read some of it,
  except the scheduler's and the page allocator's, which every CPU uses
  under their locks, and the audio mixer's and network stack's, which only
  CPU 0 uses. On x64 and x86 all RAM is write-back ([x64](x64.md#memory)).
- The engine's code and constants load once and are shared by every page:
  mapped where the packager aligned them in the resources
  (`tools/package_redmi2.py`), else copied once into a shared block
  (`kernel/protection/elf_load.c`), with 2 MiB blocks on 64-bit systems and
  1 MiB sections on ARM32.
- A private mapping takes no RAM until it is used. The CPU whose thread
  first touches a page commits it, zeroed (`vm_fault`, `include/vm.h`), and
  the kernel commits the pages a system call has it read or write. So
  mapping never fails for want of RAM: a process that touches a page when
  the pool or its quota is spent stops, as one that faults does. A page's
  quota and its memory figures count committed pages.
  `madvise(MADV_DONTNEED)` gives a page's RAM back.
- On ARM32 the first touch of an untouched megabyte of a heap mapping
  commits it whole, as a section, when a run of free pages is there and
  64 MiB of RAM and of quota remain (`arch/arm32/mmu.c`); such a megabyte
  keeps its RAM until it is unmapped. Mappings of 1 MiB or more start on a
  megabyte if one is free.
- mimalloc and JavaScriptCore's heap ask for aligned memory (`MAP_ALIGNED`).
  An unmapping of 1 MiB or more frees 32 pages per loop turn, so it does not
  hold up CPU 0 (`kernel/protection/process.c`).
- On AArch64 the page pool is the 16 largest free stretches of RAM below 4 GiB
  in the device tree, and a compressed (SORZ) initrd, as on the tablet,
  expands at boot into the smallest that holds it (`arch/arm64/boot_cache.c`).
  x64 learns memory from QEMU's PVH start information and ACPI
  ([x64](x64.md#boot)), a PC and v86 from SOS2's boot information
  ([x86](x86.md#its-start)).

## Services and SDK

- One kernel service worker runs filesystem, entropy, radio, update and page
  GPU requests, one at a time, and slow audio driver starts such as the
  Nexus 5's DSP firmware load (`audio_device`'s `pending`/`service`). It
  yields to the desktop, and while reading files at least every 2 ms.
- Only the calling thread waits. The worker copies to and from process memory
  only between its yields, so the process's other threads run on, even
  changing their mappings.
- Waiting for a phone's Adreno is not a service request: the thread sleeps
  until its job has run or timed out (`kernel/protection/gpu_adreno.c`).
- The SDK (`libsos2.a`, headers in `sdk/include/sos2`) is a bounded POSIX
  subset, not a Linux ABI: Newlib, C++ threads and TLS, clocks, private
  memory mapping, locks and `poll`. Programs are static, and what they print
  goes nowhere. System calls are in `include/user_abi.h`.

## Storage

| Path | Contents |
| --- | --- |
| `/bin`, `/apps`, `/fonts`, `/certs` | Read-only system resources |
| `/system`, `/firmware` | Kernel-only system resources |
| `/settings` | The desktop's Wi-Fi and clock settings, VNC password and battery count across restarts |
| `/data`, `/tmp` | The process's profile: its files and temporary files |
| `/data/www` | The browser's local website, `https://www.sos2.local/` |
| `/data/saved/` | The browser's last saved cookies and web storage (packs and a manifest) |
| `/tmp/state.sqlite3` | The browser's live cookie and web storage database |

All web pages share the profile `/profiles/browser`. The updater has
`/profiles/updater`, and each app `/profiles/apps/<id>`, deleted with the app.
The kernel separates profiles and WebKit separates origins. Nothing is
encrypted at rest. Filer and the [file server](#file-transfer) alone see the
whole file system: both volumes from their roots as `/data` and `/tmp`, with
every profile and the kernel's settings, and all the boot files.

| Mode | Data volume |
| --- | --- |
| RAM (`sos2.storage=ram`, the default for `make run` and `make redmi2`) | 32 MiB in RAM, until reboot |
| Persistent (`sos2.storage=disk`) | One littlefs volume over the whole disk, which the kernel never formats: `build/native-<arch>/data.img` in QEMU, a [dedicated partition](redmi2.md#persistent-storage) on the phone. While QEMU is stopped, `build/host/fs-image` reads and writes a profile's files and `tools/web_content.py` installs the local website. |
| Installed (`sos2.storage=installed`) | Persistent mode on an installed [Redmi 2](redmi2.md#installing), [tablet](gta7lite.md#updates-and-apps) or [Nexus 5](nexus5.md#installing), after the app store in the cache partition (on a PC, in the stick's `sos2-data`, or [v86's data disk](x86.md#on-copysh)). Formatted if it does not mount; a RAM session if the eMMC fails or there is no disk. |

- `/tmp` is a 24 MiB RAM volume emptied at boot (`kernel/protection/ramfs.c`).
  There a removed or replaced file stays readable through open descriptors,
  as in POSIX; in `/data` they fail with EIO.
- littlefs rewrites a file from its first changed byte to its end. SOS2's copy
  (`third_party/littlefs/upstream.json`) copies that tail 512 bytes at a time
  and programs whole 4 KiB blocks. The kernel caches the volume's last-read
  blocks (`kernel/protection/fs.c`).
- Cookies and web storage live in one SQLite database in `/tmp`, since SQLite
  changes its first page at every commit. Pages share it through kernel file
  locks (`sdk/runtime/sqlite_vfs.c`), seeing each other's changes within 250 ms.
- The first page after boot restores the database from `/data/saved`.
- Changes are saved 3 s after the last one, or 30 s after the first unsaved
  one, by one page at a time (the one that made them, or any opened later),
  from a thread of its own (`programs/browser/web_state.cpp`). A save writes
  the changed 32 KiB pieces to a new pack file, renames a new manifest over
  the old one, and removes packs no longer named. With more than four packs
  in use, it writes every piece to the new one.
- A power loss or restart loses at most the unsaved seconds, unless no page
  stayed open after the page that made a change closed.
- The usual browser rules apply (localStorage per origin, no third-party
  cookies, the pinned Public Suffix List), with 5 MiB of storage per origin
  and in all, in a database of at most 6 MiB.

## Updates

The desktop's **UPDATER** button opens the updater, the only program that may
call `SYS_UPDATE`. It downloads the device's system update (such as
`sos2-redmi2.update`, by the board the kernel names) and app packages from
GitHub Pages and hands each to the kernel (`kernel/protection/system_update.c`).

Only a system started from its installed copy (`sos2.storage=installed`)
installs. The kernel checks each file. It writes a system update, a whole boot
image, into the boot partition, first sector last (a PC's into its stick's
`sos2-system`), and an app into the unused half of its app store place. An
interrupted download leaves what ran before ([details](redmi2.md#updates)).
On [v86's data disk](x86.md#updates) it installs apps only. Other sessions show
updates but install none.

## Networking

- lwIP provides IPv4, DHCP, DNS and TCP over virtio Ethernet (QEMU), a PC's
  Ethernet ([x64](x64.md)) or the devices' own Wi-Fi drivers. TCP reports
  segments past a gap with SACK, so a lost Wi-Fi frame costs one resend.
  Pages only connect; the ports that listen are the
  [remote desktop](#remote-desktop)'s and its [file server](#file-transfer)'s,
  while it is on.
- The devices share one Wi-Fi station (`kernel/wifi`), which builds and
  parses 802.11 and runs WPA2/WPA3. The Nexus 5's FullMAC firmware joins by
  itself and reports through the station's FullMAC calls
  (`include/wifi_station.h`; [details](nexus5.md#loader-and-hardware)).
- HTTPS uses Mbed TLS 1.2/1.3, checking hostname, chain and date against the
  Mozilla roots (`/certs/roots.der`), with no fallback to HTTP. WebKit
  enforces CORS, CSP, mixed content and credentials.
- HTTP/1.1 and HTTP/2 carry bodies up to 32 MiB decoded. HTTP/2 offers each
  stream a 1 MiB window and the connection 3 MiB
  (`programs/browser/http2_session.h`). Each page reads, decrypts and decodes
  on a network thread of its own (`programs/browser/http_client.cpp`),
  holding up to 4 MiB of a response for the main thread, so sockets are read
  even during a long script.

## Web platform and rendering

SOS2 pins WPE WebKit 2.54.3, with four patches in `tools/browser/patches/`:
`platform` (the port), `javascriptcore` (its memory), `graphics` and `page`.
Each opens with what it changes.

- **JavaScript:** the baseline and DFG JIT on 64-bit systems; the interpreter
  on ARM32 (WebKit 2.54 turned its ARMv7 JIT off) and x86. The boot argument
  `sos2.jsc=` passes JavaScriptCore options to every page (in QEMU,
  `RUN_ARGS='--jsc ...'`; `REDMI2_JSC` and `GTA7LITE_JSC` on the devices).
- **First paint:** the `page` patch has a visible main frame's parser wait up
  to 100 ms for a rendering update before each of its first three external or
  long blocking scripts, once it has parsed something since it last yielded.
  So what comes before them shows first.
- **Workers and frames:** dedicated and shared workers, shared ones in the
  page's process (`programs/browser/web_workers.cpp`). Frames of any origin
  run in their page's process (`programs/browser/web_navigation.cpp`). WebCore
  keeps origins apart; a cross-origin frame gets its own in-memory storage.
  Input reaches frames, and one that fails to load stays empty.
- **Features:** what WPE WebKit enables is on (`programs/browser/web_main.cpp`),
  including some WebCore leaves off: lazy loading, the Navigation,
  Permissions, User Activation, Compression Streams, Beacon, Media
  Capabilities and Fullscreen APIs, and the cross-origin opener and embedder
  policies. Fullscreen fills the page's view between the bars. A form with
  invalid fields does not submit; the first takes the focus, with no message.
- **Not available:** IPv6, WebSocket, file uploads, IndexedDB, service
  workers, Web Audio, WebAssembly, `crypto.subtle` and WebGPU. Video plays
  only through Media Source Extensions ([Video](#video)). WebGL draws on the
  CPU, or on the phones' GPUs ([WebGL](gpu.md#webgl)). A WebSocket fails as
  if its server could not be reached (`programs/browser/web_network.cpp`).
- **Tests:** `make wpt` runs about 13,000 [web-platform-tests](wpt.md) in
  QEMU against a baseline in the repository.
- **Identity** (`programs/browser/web_navigation.cpp`): sites see Safari on
  an iPhone, so they send mobile pages; some offer HLS video, which the engine
  does not play. YouTube sees an Android WebView, which needs no attestation:
  its stream protection stops unattested players after about a minute. A Chrome
  identity fails Google's robot check.
- **Text:** FreeType, HarfBuzz and ICU, with DejaVu and Noto Color Emoji.
  SOS2 is English only: ICU's data keeps English
  (`tools/build_native_runtime.py`), DejaVu keeps upright Latin, Greek and
  common symbols (WebKit slants them for italics), and the emoji font drops
  flags (`tools/browser_fonts.py`). Other scripts draw nothing. Chinese,
  Japanese and Korean legacy encodings still decode.
- **Size:** these cuts let the system, engine included, fit each device's
  boot partition; the Nexus 5's 22 MiB is the smallest. The engine is built at
  -O2 and position-dependent, and branch filters make its call targets
  absolute before compression (`include/boot_bundle.h`).

### Rendering

- WebKit draws with Skia on the CPU into a retained backing store per page,
  or with Skia's GL backend on a GPU: QEMU's virgl, or the Nexus 5's Adreno
  ([GPU](gpu.md)). Scrolling moves pixels and repaints only what is exposed.
  Pages send the kernel only changed pixels.
- A CPU compositor (`programs/browser/web_compositor.h`) draws animated
  layers and videos, redrawing only what changed, with up to 24 MiB of layer
  pixels. Layers it cannot draw (masks, blend modes, beyond the budget) are
  painted flattened. A video presenter thread (`programs/browser/web_main.cpp`)
  shows a playing video's frames while scripts hold the main thread.
- Fixed elements that overlap layers become layers. The visual viewport is
  off, so scrolling only moves fixed elements; the layout viewport still
  follows scrolling, for intersection observers.
- Filters are painted with their layer. Blurs with a deviation above 8 pixels
  run at reduced resolution.

## Desktop and input

- The desktop ([README](../README.md)) is landscape, scaled to fill the
  screen: 480 pixels tall and as wide as the screen's shape makes it
  (`kernel/display.c`), 853 at 16:9 and 804 on the tablet. A PC monitor
  squarer than 4:3 or wider than 2.4:1 shows bars. A 48-pixel header sits
  above the page surface, the screen's width by 432 (`SYS_SURFACE_WIDTH`).
  The surface is the program's own: a web page's side bar takes its left 48
  columns, an app uses all of it. The touch keyboard leaves either 218 rows.
- The phones' and the tablet's panels scan out portrait, so they are held
  sideways and show the desktop turned a quarter (`include/graphics.h`).
  CPU 0 scales a page's new frame into the screen 16,384 pixels per loop turn
  and shows it once whole.

| Screen | Top bar |
| --- | --- |
| Desktop | SOS2, **WI-FI**, the status lines, the UTC time and the battery |
| Wi-Fi | SOS2, **Home**, the time and the battery |
| Page or app | **Close**, **Home**, the title, the time and the battery |

- A web page has a side bar on the left, as wide as the top bar is tall,
  with two square buttons from the top: Back (an arrow) and Refresh (a
  turning arrow). Back goes to the page's previous address and is dim when
  there is none; Refresh loads the address shown again. The browser program
  draws the bar into its surface and takes its taps
  (`programs/browser/web_bar.h`); the kernel knows nothing of it, and of a
  page's history only the address shown. The page lays out in the columns
  to the bar's right, which it also sees as its screen. Apps have no side
  bar, and the touch keyboard leaves both buttons in view.

- Under its top bar the desktop has the address field with **OPEN**, the
  open pages as cards, the system programs' buttons, **FILER** and
  **UPDATER**, and along the bottom the dock, a band with the apps. A green
  bar under a button or a dock icon marks a program that is running.
- The status lines, in small type beside **WI-FI** on the top bar, tell the
  storage (persistent or a RAM session) and the remote desktop's viewer
  while one is connected, then in green what does not work and the answer
  to the last action. Three lines fit; of more, the last three show.
- The desktop and its Wi-Fi screen share their measures
  (`include/page_host.h`): 16-pixel margins, buttons 104 by 36 pixels, text
  fields as tall, 6 pixels between the buttons or cards of a group and 12
  between groups.

- Every device shows **Home**, key or not; a Home key (Alt+Home in QEMU)
  does the same: it shows the desktop. Nothing handles a Back key: Back is
  a button where there is somewhere to go back to, in a web page's side
  bar and on a Wi-Fi network's page: **CONNECT** or **FORGET**, then
  **BACK**, to the list. Like **PREVIOUS** and **NEXT** on the list, the two
  share the width between the margins, 12 pixels apart.
- Dragging scrolls; a move of up to six pixels is a tap. On the phones,
  buttons and keys give a 15 ms buzz (`kernel/protection/haptics.c`).
- Pages get touchstart, touchmove and touchend as from a phone's browser,
  then a tap's mouse events and click (`programs/browser/web_input.cpp`).
  Cancelling touchstart, or touchmove before the drag scrolls, keeps it from
  scrolling; cancelling touchstart or touchend drops the click.
- Header, keyboard and desktop input, including Wi-Fi passwords, never
  reaches a page.
- USB keyboards and mice work on every device (`kernel/usb/hid.c`): on a PC's
  xHCI ports, on the phones through a micro-USB OTG adapter (their ChipIdea
  controllers as EHCI hosts, `kernel/usb/ehci.c`), and in the tablet's USB-C
  port. The mouse acts as a finger and its wheel scrolls, with an arrow drawn
  over the screen (`kernel/cursor.c`). A device's port takes one device,
  without hubs; why one fails shows in the status lines.

## Remote desktop

SOS2 starts its VNC server automatically at boot (`kernel/net/remote_desktop.c`,
RFB 3.8 on TCP port 5900). Connect a viewer on the same network using the
address and the password on the Wi-Fi screen: the password is the label of
the button left of **SCAN NETWORKS**. The Wi-Fi screen also shows the
address on Ethernet. The button shows **VNC WAIT** while the password is
being prepared. Tap it to turn the server off for this boot, with its
[file transfer](#file-transfer). Tap **REMOTE** to turn both back on. A
status line on the desktop's top bar names the connected viewer.

- The viewer's mouse button is a finger and its wheel scrolls. Its keys are
  a keyboard's: it sends characters, which become the US layout's keys that
  pages are told.
- On first use, SOS2 generates eight random capital letters and digits.
  With persistent storage it saves them before accepting a viewer and reuses
  them on later boots. Filer shows the file at `/data/settings/vnc`. SOS2
  replaces a malformed password record and retries temporary storage errors.
  Turning VNC off and on keeps the same password. A RAM-only session keeps
  its password until shutdown.
- One viewer at a time: a new one that knows the password takes the place
  of the last. Only addresses on the device's own subnet connect, and after
  a wrong password, a viewer's or an FTP client's, none is checked for 2 s.
- VNC's password check is DES and nothing after it is encrypted, the
  password aside, nor is anything of FTP's (AUTH TLS is refused): for a
  network whose computers are trusted.
- The kernel keeps a copy of what the viewer has, 1.6 MiB while one is
  connected (and 128 KiB for what the viewer sends), and sends the 16-pixel
  tiles that differ from it, where the display's damage says to look. A
  page's scroll goes as a move of the viewer's own pixels (CopyRect). Tiles
  go as Hextile or raw, in the viewer's pixel format: the desktop at rest
  takes 13 KB, a wheel step down an article about 20 KB. Each loop turn
  compares or sends at most 64 tiles.
- No sound or clipboard crosses; files go by [FTP](#file-transfer). While
  the screen is off the viewer's input goes nowhere, and the phones and the
  tablet drop the viewer, as their Wi-Fi leaves the network in standby. In
  v86 no viewer of your network reaches it: its network card ends at a
  proxy that the browser tab connects to.
- In QEMU, `RUN_ARGS='--remote-port 5900'` forwards port 5900 on localhost
  to the guest for `make run`, `make x64-run` and `make x86-run`, and
  `--files-port 2121` port 2121 to the file server's port 21, with its data
  ports 40000-40003 at the same numbers. For an unattended session,
  `make run` and `make x86-run` also accept `RUN_ARGS='--remote PASSWORD'`.
  This overrides the password for that boot (`sos2.remote=PASSWORD`) and
  forwards ports 5900 and 2121 by default. The next normal boot uses the
  device's own password.
  With virgl, a viewer needs CPU frames. Pages opened while a viewer is
  connected present them. A page already open gives up its GPU until it is
  opened again.

### File transfer

The kernel's FTP server (`kernel/net/file_server.c`, RFC 959 on TCP port
21, with RFC 2428's EPSV and EPRT and RFC 3659's SIZE, REST, MLSD and MLST)
is on while the remote desktop is and takes its password, with any user
name: `ftp://ADDRESS/` in a client such as FileZilla, or
`curl -u sos2:PASSWORD ftp://ADDRESS/data/`.

- It sees what Filer sees: `/data` and `/tmp` from their roots, writable,
  and the system's files (`/bin`, `/apps`, `/fonts`, `/certs` and the boot
  files), read-only. Listings show which: `drwxr-xr-x` against
  `dr-xr-xr-x`.
- Up to four clients at a time, each with one transfer. Transfers are
  binary (TYPE A is taken and sends the bytes unchanged). Passive mode
  listens on port 40000 plus the session's number (40000-40003), below the
  ports lwIP gives the connections the device opens; active mode connects
  only to the client's own address. Uploads and downloads resume from REST,
  APPE appends, and ABOR stops a transfer.
- The file work runs a step at a time (32 KiB) on the kernel's I/O worker,
  between pages' file calls and the Wi-Fi settings, so a transfer never
  holds a page's own file calls up for long. A logged-in client holds
  128 KiB, a TCP window, for its transfers.
- A client is dropped after 60 s without logging in, after 10 minutes
  idle, and as a viewer is: when the network or the remote desktop goes
  off, in standby on the phones and the tablet. In v86 none reaches it.

## Video

- Pages play video only through Media Source Extensions: fragmented MP4 with
  H.264 (8-bit Baseline, Main or High) and AAC (LC or HE), at a rate of 1.
  Pages are told that video above 1280×720 (854×480 on ARM32) or 30 frames
  per second is unsupported, so YouTube picks what the device decodes. Each
  source buffer keeps at most 64 MiB (24 MiB on ARM32).
- The media engine decodes each track on its own thread with FFmpeg's H.264
  and AAC decoders, the only parts of FFmpeg built
  (`tools/build_native_render.py`, LGPL 2.1); H.264 uses up to four more
  threads. Decoders hold about three seconds of samples (four of AAC). Source:
  `tools/browser/native-port/Source/WebCore/platform/graphics/sos2`.
- Decoder threads scale each frame to its shown size and convert it to RGB,
  so the compositor copies it unscaled. Frames shown above 1280×720 keep
  their size and are scaled on the page's main thread.
- A page has one [audio stream](#audio), taken by its first video with sound;
  playback may start, with sound, without a tap. Frames follow that stream as
  heard, or monotonic time without sound, taken `display_us` early so that
  picture and sound match.

## Audio

- A page or app may open one output stream (`sos2_audio`, `SYS_AUDIO`) of
  16-bit stereo at 48 kHz. Writes never block: the kernel queues up to 0.5 s
  per stream. The mixer (`kernel/audio/audio.c`) sums the streams and
  saturates the total. Without a working audio device, streams play silently
  at the same rate.
- `played - latency` counts the frames heard: the clock video follows.
  `display_us` is the average time from a page's present to the display
  showing it.

| Machine | Output | Driver |
| --- | --- | --- |
| QEMU | virtio-sound | `kernel/audio/virtio_snd.c` |
| Redmi 2 | Loudspeaker, mono | `boards/redmi2/audio.c` ([details](redmi2.md#sound)) |
| Nexus 5 | Loudspeaker, mono, through the audio DSP | `boards/nexus5/audio.c` ([details](nexus5.md#sound)) |
| Tablet | Speakers, or headphones in its jack | `boards/gta7lite/audio.c` ([details](gta7lite.md)) |
| PC | HD Audio | `boards/pc/hda.c` ([details](x64.md)) |

The devices' volume keys step the volume, with shared steps and key timing
(`audio_mix_volume`, `kernel/volume_keys.c`). Where no codec keeps a volume
(PC, QEMU), the drivers apply a mixer volume at the same steps, which a
keyboard's volume keys step (`audio_volume_step`). `make run` plays through
PulseAudio or PipeWire when one runs; `RUN_ARGS='--audio none'` leaves the
device out, and `'--audio wav:FILE'` records it.

## Native apps

Native apps are static SDK programs with a 48×48 icon and a name of up to 12
characters (`include/apps.h`). QEMU's development bundle builds them in; an
installed system keeps them in an app store ([details](redmi2.md#apps)). The
dock shows up to ten, one instance each. An app runs like a page, with its
own profile, and starts only on the ABI it was built for (`USER_ABI_VERSION`).
Sources live in `apps/<id>/`: `app.json` (the name and any SDK `libraries`,
such as `console`, `sdk/console`'s terminal), `icon.txt` (pixel art) and C
files, built by `tools/build_native_apps.py`.
The **Calculator** gives multiplication and division precedence, shows
`Error` on division by zero and takes keyboard input. [**Rabbit**](rabbit.md)
provides an interactive prompt and runs scripts stored in its profile.
Those scripts can be edited in Filer.

## Power and standby

The power button toggles standby (Machine > Power Down in QEMU's window).
Standby turns the screen off and freezes every page. Kernel services keep
running, but Wi-Fi leaves its network until standby ends. On the Redmi 2 the
display, touch controller, Wi-Fi radio, GPU and secondary cores power down as
Linux and the vendor kernel do it, and the whole chip sleeps between 1 s polls
of the power key: standby draws 6.0 mA, about two weeks on the battery.

## Time

- The kernel's clock (`time_us`) converts the generic timer's count (on x64
  and x86, the TSC shifted right by 4) exactly, multiplying by the
  frequency's reciprocal, as ARM32 has no 64-bit division. CPU 0's loop reads
  it once per turn (`loop_time_us`) for its periodic checks.
- An SNTP client sets UTC after DHCP and hourly, from Cloudflare's time
  service. Replies must match a random cookie, but SNTP is not authenticated.
- Monotonic timers never jump. There are no time zones. With persistent
  storage, an RTC calibration keeps the time across reboots.
