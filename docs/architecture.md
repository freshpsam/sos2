# Architecture

SOS2 is a native kernel with the desktop and drivers built in, built for one
architecture at a time: ARM32 (QEMU, the [Redmi 2](redmi2.md), the
[Nexus 5](nexus5.md)), AArch64 (QEMU, the [Galaxy Tab A7 Lite](gta7lite.md)),
[x64](x64.md) (QEMU's microvm and PCs) or 32-bit [x86](x86.md) (the v86
emulator). Apps are web pages, plus [native apps](#native-apps). The system's
own programs are the engine, `/bin/sos2-browser`, one process per open page;
the [updater](#updates), `/bin/sos2-updater`; and Filer, the file explorer and
text editor, `/bin/sos2-filer`.

## Processes and CPUs

- Each page or app is a static ELF process in its own address space, with up
  to 544 MiB (1 GiB on 64-bit systems) and 64 threads, within free RAM. The
  kernel preempts user code every 5 ms. A fault ends only that process, and
  **Close** reclaims even a hung page.
- Up to four CPUs run on ARM32, eight on the others. CPU 0 owns the desktop,
  the drivers, the network and the files. Each other CPU runs page and app
  threads by itself and handles the calls that concern only the thread and
  its process (`process_slice_end` in `kernel/protection/process.c`): first
  touches of pages, new mappings, locks and waits, sleeps and clocks. Calls
  for a device, the network, a file or the desktop wait for CPU 0, which
  takes them between its loop's steps. With no other CPU, CPU 0 runs the
  threads too, a slice per loop turn.
- One lock holds the scheduler's state, one the page pool, and two each
  process's memory: its ranges and its table entries (`include/spinlock.h`).
  The kernel runs with interrupts off and never waits while it holds one. A
  kernel fault or panic on another CPU stops the system on CPU 0's error
  screen.
- A page's threads run at once. Only unmapping, protecting or discarding
  memory and suspending a thread pause its other threads: CPU 0 does these
  once none of them is on a CPU.
- With no work, CPU 0 waits up to 8 ms between input polls, less for earlier
  thread deadlines and network polls.
- A page with under 64 MiB left, of its quota or of free RAM, has WebKit drop
  its caches, decoded images and compiled code and collect garbage
  (`programs/browser/web_main.cpp`). A page that touches memory when none is
  left stops, so with under 64 MiB of RAM free the kernel parks the web page
  shown least recently, silent ones first, never the one on screen or an app
  (`kernel/protection/page_host.c`). Its process ends; its card stays on the
  desktop, darker, and reloads the page when opened.
- When the last page closes, free memory must be back at its post-boot
  baseline, or the kernel panics.

## Memory

- Page permissions protect kernel and device memory and keep code read-only.
  Writable memory is never executable, except in the 64-bit engine's 64 MiB
  JIT window, which only page processes may map. Stacks have guard pages, and
  kernel faults run on stacks of their own. System calls check every user
  buffer, and devices never DMA into user memory. 64-bit user space lies
  above 4 GiB.
- On ARM, user memory and the kernel's code, constants and private data are
  write-back and inner shareable, as Linux sets them up (ARM32 through TEX
  remap, `include/arm_cache.h`), and the MMU walks cached tables. The
  kernel's other mutable data is uncached, since devices read some of it,
  except what the linker scripts place apart, such as the scheduler's, the
  page allocator's, the network stack's and the audio mixer's. On x64 and
  x86 all RAM is write-back.
- The engine's code and constants are shared by every page, and those of the
  GL library, `/lib/sos2-gles` ([GPU](gpu.md#the-gl-library)), by every
  process: mapped in place where the packager aligned them in the resources
  (`tools/runtime_bundle.py`), else copied once into a shared block
  (`kernel/protection/elf_load.c`, `vm_shared.c`) of 2 MiB blocks on 64-bit
  systems and x86, 1 MiB sections on ARM32.
- A private mapping takes no RAM until it is used. The CPU whose thread
  first touches a page commits it, zeroed (`vm_fault`, `include/vm.h`), and
  the kernel commits the pages a system call reads or writes. So mapping
  never fails for want of RAM: a process that touches a page when the pool
  or its quota is spent stops, as one that faults does. Quotas and memory
  figures count committed pages.
- An unmapping of 1 MiB or more frees 32 pages per loop turn, so it does not
  hold up CPU 0.
- On 64-bit systems and x86 the page pool is up to 16 of the largest free
  stretches of RAM, below 4 GiB on AArch64 and below the user window on x64
  and x86, and a compressed (SORZ) initrd expands at boot into the smallest
  that holds it (`include/boot_memory.h`). AArch64 learns its RAM from the
  device tree, x64 from QEMU's PVH start information and ACPI
  ([x64](x64.md#boot)), a PC and v86 from SOS2's boot information
  ([x86](x86.md#its-start)).

## Services and SDK

- One kernel service worker runs file system, entropy, radio, update and GPU
  requests, one at a time, and slow audio starts such as the Nexus 5's DSP
  firmware load. It yields to the desktop, and while reading files at least
  every 2 ms. Only the calling thread waits: the worker copies to and from
  process memory only between its yields, so the process's other threads run
  on, even changing their mappings.
- A thread waiting for a phone's Adreno sleeps until its job has run or
  timed out (`kernel/protection/gpu_adreno.c`), without the worker.
- The SDK, `libsos2.a` over Newlib, is a POSIX subset, not Linux's ABI.
  Programs are static. The [Programmer's manual](manual.md) describes it and
  the system calls (`include/user_abi.h`).

## Storage

| Path | Contents |
| --- | --- |
| `/bin`, `/apps`, `/lib`, `/fonts`, `/certs` | Read-only system resources |
| `/system`, `/firmware` | The kernel's resources, hidden from programs but Filer |
| `/settings` on the data volume | The desktop's Wi-Fi and clock settings, VNC password and battery count |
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
| Persistent (`sos2.storage=disk`) | One littlefs volume over the whole disk, which the kernel never formats: `build/native-<arch>/data.img` in QEMU, a [dedicated partition](redmi2.md#persistent-storage) on the Redmi 2. While QEMU is stopped, `build/host/fs-image` reads and writes a profile's files and `tools/web_content.py` installs the local website. |
| Installed (`sos2.storage=installed`) | Persistent mode on an installed [Redmi 2](redmi2.md#installing), [tablet](gta7lite.md#updates-and-apps) or [Nexus 5](nexus5.md#installing), after the app store in the cache partition (on a PC, in the stick's `sos2-data`; in v86, on [its data disk](x86.md#on-copysh)). Formatted if it does not mount; a RAM session if the eMMC fails or there is no disk. |

- `/tmp` is a 24 MiB RAM volume emptied at boot (`kernel/protection/ramfs.c`).
  There a removed or replaced file stays readable through open descriptors,
  as in POSIX; in `/data` they fail with EIO.
- littlefs rewrites a file from its first changed byte to its end. SOS2's copy
  (`third_party/littlefs/upstream.json`) copies that tail 512 bytes at a time
  and programs whole 4 KiB blocks. The kernel caches the volume's last-read
  blocks (`kernel/protection/fs.c`).
- Cookies and web storage live in one SQLite database in `/tmp`, since SQLite
  changes its first page at every commit. Pages share it through kernel file
  locks (`sdk/runtime/sqlite_vfs.c`), seeing each other's changes within
  250 ms. The first page after boot restores it from `/data/saved`.
- Changes are saved 3 s after the last one, or 30 s after the first unsaved
  one, by one page at a time, from a thread of its own
  (`programs/browser/web_state.cpp`). A save writes the changed 32 KiB pieces
  to a new pack file, renames a new manifest over the old one, and removes
  packs no longer named; with more than four packs in use, it writes every
  piece to the new one. A power loss or restart loses at most the unsaved
  seconds, unless no page stayed open after the page that made a change
  closed.
- The usual browser rules apply (localStorage per origin, no third-party
  cookies, the pinned Public Suffix List), with 5 MiB of storage per origin
  and in all, in a database of at most 6 MiB.
- IndexedDB keeps each page's databases in that page's memory, as a private
  window does, through WebCore's own database server in the page's process
  (`programs/browser/web_indexeddb.cpp`): they last while the page's process
  does, and other pages do not see them. Values holding a Blob or File are
  refused.

## Updates

The desktop's **UPDATER** opens the updater, the only program that may call
`SYS_UPDATE`. It downloads the device's system update (such as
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
- HTTP/1.1 and HTTP/2 carry bodies up to 32 MiB decoded, compressed with
  gzip, deflate or brotli (`br`). As in other browsers, brotli is asked for
  only over HTTPS, an HTTP/1.1 line may end at a bare LF, and a status may be
  any three digits from 100, past 599 too. HTTP/2 offers each stream a 1 MiB
  window and the connection 3 MiB (`programs/browser/http2_session.h`). Each
  page reads, decrypts and decodes on a network thread of its own
  (`programs/browser/http_client.cpp`), holding up to 4 MiB of a response for
  the main thread, so sockets are read even during a long script.
- A response with no type, or an unknown one, takes the type its first 1445
  bytes show (the MIME Sniffing standard's rules), for pages and their
  subresources; XMLHttpRequest and `fetch()` do not sniff. A synchronous
  XMLHttpRequest holds the page's main thread until it ends, with no timeout
  of its own, as the standard has it: up to the two minutes any load may take.
  Redirects end after 20, as fetch's do. Request bodies may hold Blobs and
  Files made by scripts (`programs/browser/web_network.cpp`).

## Web platform

SOS2 pins WPE WebKit 2.54.3, with four patches in `tools/browser/patches/`:
`platform` (the port), `javascriptcore` (its memory), `graphics` and `page`.
Each opens with what it changes.

- **JavaScript:** the baseline and DFG JIT on 64-bit systems; the interpreter
  on ARM32 (WebKit 2.54 turned its ARMv7 JIT off) and x86. The boot argument
  `sos2.jsc=` passes JavaScriptCore options to every page (in QEMU,
  `RUN_ARGS='--jsc ...'`; `REDMI2_JSC` and the like on the devices).
- **First paint:** the `page` patch has a visible main frame's parser wait up
  to 100 ms for a rendering update before each of its first three external or
  long blocking scripts, once it has parsed something since it last yielded,
  so what comes before them shows first.
- **Event loop:** a page's loop runs WebKit's run loop once a pass, then
  waits for events up to 8 ms, no longer than WebKit's next timer and not at
  all while WebKit has work queued (`programs/browser/web_main.cpp`). Work
  that another thread queues during a wait runs when the wait ends.
- **Workers and frames:** dedicated and shared workers, shared ones in the
  page's process (`programs/browser/web_workers.cpp`). Frames of any origin
  run in their page's process (`programs/browser/web_navigation.cpp`). WebCore
  keeps origins apart; a cross-origin frame gets its own in-memory storage.
- **Features:** what WPE WebKit enables is on (`programs/browser/web_main.cpp`),
  and some WebCore leaves off: lazy loading, the Navigation, Permissions,
  User Activation, Compression Streams, Beacon, Media Capabilities and
  Fullscreen APIs, and the cross-origin opener and embedder policies. So are
  scoped custom element registries, which Safari ships and WebKit enables on
  Apple's systems alone. Fullscreen fills the page's view between the bars. A
  form with invalid fields does not submit; the first takes the focus, with
  no message.
- **Date, time and colour controls:** a date, time, date-and-time, month or
  week control is a row of fields, as on a Mac; the week control, which
  WebKit lacks, follows Chrome's. Digits from the keyboard fill the field in
  focus, and `/`, `-`, `:` or an arrow moves to the next. A colour control
  opens the browser's own panel over the page's view, the control's
  suggestions and 72 swatches (`programs/browser/web_picker.cpp`).
- **Not available:** IPv6, WebSocket, choosing a file to upload, service
  workers, Web Audio, WebAssembly, `crypto.subtle` and WebGPU. A WebSocket
  fails as if its server could not be reached
  (`programs/browser/web_network.cpp`). Video plays only through Media Source
  Extensions ([Video](#video)).
- **Tests:** `make wpt` runs about 13,000 [web-platform-tests](wpt.md) in
  QEMU against a baseline in the repository.
- **Identity** (`programs/browser/web_navigation.cpp`): sites see Safari on
  an iPhone, so they send mobile pages; some offer HLS video, which the engine
  does not play. YouTube sees an Android WebView, which needs no attestation:
  its stream protection stops unattested players after about a minute. A
  Chrome identity fails Google's robot check.
- **Text:** FreeType, HarfBuzz and ICU, with DejaVu and Noto Color Emoji.
  HarfBuzz shapes text, so it is kerned and ligated as on WPE, icon fonts
  that name their glyphs with ligatures included. A page's own fonts load
  as TrueType, OpenType, WOFF or WOFF2. FreeType unpacks WOFF2 with brotli,
  once per font, so a variable font's instances share one copy
  (`tools/browser/native-port/Source/WebCore/platform/graphics/sos2/WOFFFileFormatSOS2.cpp`);
  they follow weight, width, slant, optical size and
  `font-variation-settings`. SOS2 is English only: ICU's data keeps English
  (`tools/build_native_runtime.py`), DejaVu keeps upright Latin, Greek and
  common symbols (WebKit slants them for italics), and the emoji font drops
  flags (`tools/browser_fonts.py`). Other scripts draw only in a page's own
  fonts. Chinese, Japanese and Korean legacy encodings still decode.
- **Size:** these cuts let the system, engine included, fit each device's
  boot partition; the Nexus 5's 22 MiB is the smallest. The engine is built at
  -O2 and position-dependent, and branch filters make its and the GL
  library's call targets absolute before compression
  (`include/boot_bundle.h`).

### Rendering

- WebKit paints with Skia on the CPU into a retained backing store per page;
  a GPU draws only WebGL ([GPU](gpu.md)). Scrolling moves pixels and
  repaints only what is exposed. Pages send the kernel only changed pixels.
- A CPU compositor (`programs/browser/web_compositor.h`) draws animated
  layers and videos, redrawing only what changed, with up to 24 MiB of layer
  pixels. Layers it cannot draw (masks, blend modes, beyond the budget) are
  painted flattened. A video presenter thread shows a playing video's frames
  while scripts hold the main thread.
- Fixed elements that overlap layers become layers. The visual viewport is
  off, so scrolling only moves fixed elements; the layout viewport still
  follows scrolling, for intersection observers.
- Filters are painted with their layer. Blurs with a deviation above 8 pixels
  run at reduced resolution.

## Desktop and input

- The desktop ([README](../README.md)) is landscape, scaled to fill the
  screen: 480 pixels tall and as wide as the screen's shape makes it
  (`kernel/display.c`), 853 at 16:9 and 804 on the tablet. A PC monitor
  squarer than 4:3 or wider than 2.4:1 shows bars. A 48-pixel top bar sits
  above the program's surface, the screen's width by 432.
- The phones' and the tablet's panels scan out portrait, so they are held
  sideways and show the desktop turned a quarter (`include/graphics.h`).
  CPU 0 scales a page's new frame into the screen 16,384 pixels per loop turn
  and shows it once whole.

| Screen | Top bar |
| --- | --- |
| Desktop | SOS2, **WI-FI**, the status lines, the UTC time and the battery |
| Wi-Fi | SOS2, **Home**, the time and the battery |
| Page or app | **Close**, **Home**, the title, the time and the battery |

- Under its top bar the desktop has the address field with **OPEN**, the
  open pages as cards, the system programs' buttons, **FILER** and
  **UPDATER**, and along the bottom the dock, a band with the apps. A green
  bar under a button or a dock icon marks a program that is running.
- The status lines, in small type beside **WI-FI**, tell the storage
  (persistent or a RAM session) and the remote desktop's viewer while one is
  connected, then in green what does not work and the answer to the last
  action. Of more than three, the last three show.
- The desktop and its Wi-Fi screen share their measures
  (`include/page_host.h`): 16-pixel margins, buttons 104 by 36 pixels, text
  fields as tall, 6 pixels between the buttons or cards of a group and 12
  between groups.
- A web page has a side bar on the left, 48 pixels wide, with two square
  buttons: Back, dim when there is nowhere to go back to, and Refresh. The
  browser program draws the bar into its surface and takes its taps
  (`programs/browser/web_bar.h`); the kernel knows nothing of it, and of a
  page's history only the address shown. The page lays out to the bar's
  right. Apps have the whole surface.
- **Home**, or a Home key (Alt+Home in QEMU), shows the desktop. Nothing
  handles a Back key: Back is a button where there is somewhere to go back
  to, in a web page's side bar and on a Wi-Fi network's page.
- The touch keyboard leaves 218 rows of the surface in view.
- Dragging scrolls; a move of up to six pixels is a tap. On the phones,
  buttons and keys give a 15 ms buzz (`kernel/protection/haptics.c`).
- Pages get touchstart, touchmove and touchend as from a phone's browser,
  then a tap's mouse events and click (`programs/browser/web_input.cpp`).
  Cancelling touchstart, or touchmove before the drag scrolls, keeps it from
  scrolling; cancelling touchstart or touchend drops the click.
- Top bar, keyboard and desktop input, Wi-Fi passwords included, never
  reaches a page.
- USB keyboards and mice work on every device (`kernel/usb/hid.c`): on a PC's
  xHCI ports, on the phones through a micro-USB OTG adapter (their ChipIdea
  controllers as EHCI hosts, `kernel/usb/ehci.c`), and in the tablet's USB-C
  port. The mouse acts as a finger and its wheel scrolls, with an arrow drawn
  over the screen (`kernel/cursor.c`). A port takes one device, without
  hubs; why one fails shows in the status lines.

## Remote desktop

SOS2 starts its VNC server at boot (`kernel/net/remote_desktop.c`, RFB 3.8 on
TCP port 5900). A viewer on the same network connects with the address and
the password the Wi-Fi screen shows: the password is the label of the button
left of **SCAN NETWORKS** (**VNC WAIT** while it is being prepared). Tapping
it turns the server and its [file transfer](#file-transfer) off for this
boot; **REMOTE** turns both back on. A status line on the desktop names the
connected viewer.

- The viewer's mouse button is a finger and its wheel scrolls. It sends
  characters, which become the US layout's keys.
- On first use, SOS2 generates eight random capital letters and digits. With
  persistent storage it saves them before accepting a viewer and reuses them
  on later boots (`/data/settings/vnc` in Filer, which shows each volume from
  its root); a RAM session keeps them
  until shutdown.
- One viewer at a time: a new one that knows the password takes the place
  of the last. Only addresses on the device's own subnet connect, and after
  a wrong password, a viewer's or an FTP client's, none is checked for 2 s.
- VNC's password check is DES and nothing after it is encrypted, nor is
  anything of FTP's (AUTH TLS is refused): for a network whose computers are
  trusted.
- The kernel keeps a copy of what the viewer has, 1.6 MiB at 16:9 while one
  is connected, and sends the 16-pixel tiles that differ from it, where the
  display's damage says to look, at most 64 a loop turn. A page's scroll goes
  as CopyRect. Tiles go as Hextile or raw, in the viewer's pixel format: the
  desktop at rest takes 13 KB, a wheel step down an article about 20 KB.
- No sound or clipboard crosses; files go by [FTP](#file-transfer). While
  the screen is off the viewer's input goes nowhere, and the phones and the
  tablet drop the viewer, as their Wi-Fi leaves the network in standby. In
  v86 no viewer reaches it: its network card ends at a proxy.
- In QEMU, `RUN_ARGS='--remote-port 5900'` forwards port 5900 on localhost
  to the guest for `make run`, `make x64-run` and `make x86-run`, and
  `--files-port 2121` port 2121 to the file server's port 21, with its data
  ports 40000-40003 at the same numbers. `make run` and `make x86-run` also
  take `RUN_ARGS='--remote PASSWORD'`, for an unattended session: it sets the
  password for that boot (`sos2.remote=PASSWORD`) and forwards ports 5900
  and 2121.

### File transfer

The kernel's FTP server (`kernel/net/file_server.c`, RFC 959 on TCP port
21, with RFC 2428's EPSV and EPRT and RFC 3659's SIZE, REST, MLSD and MLST)
is on while the remote desktop is and takes its password, with any user
name: `ftp://ADDRESS/` in a client such as FileZilla, or
`curl -u sos2:PASSWORD ftp://ADDRESS/data/`.

- It sees what Filer sees: `/data` and `/tmp` from their roots, writable,
  and the system's resources and boot files, read-only (`drwxr-xr-x`
  against `dr-xr-xr-x` in listings).
- Up to four clients at a time, each with one transfer. Transfers are
  binary (TYPE A sends the bytes unchanged). Passive mode listens on port
  40000 plus the session's number (40000-40003); active mode connects only
  to the client's own address. REST resumes uploads and downloads, APPE
  appends, and ABOR stops a transfer.
- The file work runs 32 KiB at a time on the service worker, between pages'
  file calls, so a transfer never holds them up for long. A logged-in client
  holds 128 KiB, a TCP window, for its transfers.
- A client is dropped after 60 s without logging in, after 10 minutes idle,
  and as a viewer is: when the network or the remote desktop goes off, and
  in standby on the phones and the tablet.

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

- A page or app may open one output stream (`SYS_AUDIO_WRITE`) of 16-bit
  stereo at 48 kHz. Writes never block: the kernel queues up to 0.5 s per
  stream. The mixer (`kernel/audio/audio.c`) sums the streams and saturates
  the total. Without a working audio device, streams play silently at the
  same rate.
- `played - latency` counts the frames heard: the clock video follows.
  `display_us` is the average time from a page's present to the display
  showing it.

| Machine | Output | Driver |
| --- | --- | --- |
| QEMU | virtio-sound | `kernel/audio/virtio_snd.c` |
| Redmi 2 | Loudspeaker, mono | `boards/redmi2/audio.c` ([details](redmi2.md#sound)) |
| Nexus 5 | Loudspeaker, mono, through the audio DSP | `boards/nexus5/audio.c` ([details](nexus5.md#sound)) |
| Tablet | Speakers, or headphones in its jack | `boards/gta7lite/audio.c` ([details](gta7lite.md#loader-and-hardware)) |
| PC | HD Audio | `boards/pc/hda.c` ([details](x64.md#its-devices)) |

The devices' volume keys step the volume, with shared steps and key timing
(`audio_mix_volume`, `kernel/volume_keys.c`). Where no codec keeps a volume
(PC, QEMU), the drivers apply a mixer volume at the same steps, which a
keyboard's volume keys step (`audio_volume_step`). `make run` plays through
PulseAudio or PipeWire when one runs; `RUN_ARGS='--audio none'` leaves the
device out, and `'--audio wav:FILE'` records it.

## Native apps

Native apps are static SDK programs with a 48×48 icon and a name of up to 12
characters (`include/apps.h`), each in `apps/<id>/` and built by
`tools/build_native_apps.py`. QEMU's development bundle builds them in; an
installed system keeps them in an app store ([details](redmi2.md#apps)). The
dock shows up to ten, one instance each. An app runs like a page, with its
own profile, and starts only on the ABI it was built for. The
[Programmer's manual](manual.md#part-2-writing-an-app) tells how to write
one. **Calculator** is one; [**Rabbit**](rabbit.md) runs scripts kept in its
profile, which Filer edits.

## Power and standby

The power button toggles standby (Machine > Power Down in QEMU's window).
Standby turns the screen off and freezes every page. Kernel services keep
running, but Wi-Fi leaves its network until standby ends. On the Redmi 2 the
display, touch controller, Wi-Fi radio, GPU and secondary cores power down as
Linux and the vendor kernel do it, and the whole chip sleeps 10 s at a time,
woken at once by the power key: standby draws 6.0 mA, about two weeks on the
battery.

## Time

- The kernel's clock (`time_us`) converts the generic timer's count (on x64
  and x86, the TSC shifted right by 4) exactly, multiplying by the
  frequency's reciprocal, as ARM32 has no 64-bit division. CPU 0's loop reads
  it once per turn (`loop_time_us`) for its periodic checks.
- An SNTP client sets UTC after DHCP and hourly, from Cloudflare's time
  service. Replies must match a random cookie, but SNTP is not authenticated.
- Monotonic timers never jump. There are no time zones. With persistent
  storage, an RTC calibration keeps the time across reboots.
