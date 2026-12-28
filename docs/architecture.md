# Architecture

How SOS2 works inside, for those who change it: its parts, why they are as
they are, their limits and where to look. How to use it, and its system
calls, are in the [manual](manual.md), its folders in the
[README](../README.md#source-map), each device's hardware in the device's
document, and what is missing in the [roadmap](roadmap.md). The comments in
the files named here say more.

- [The parts](#the-parts), [the start](#the-start), [the main
  loop](#the-main-loop)
- [Processes and CPUs](#processes-and-cpus), [memory](#memory),
  [storage](#storage), [updates](#updates), [networking](#networking),
  [desktop and input](#desktop-and-input)
- [The browser](#the-browser): pages, loading, what pages store, workers,
  drawing, [video](#video) and [audio](#audio)
- [Remote desktop](#remote-desktop), [file transfer](#file-transfer),
  [Telnet](#telnet)
- [Shell and apps](#shell-and-apps), [power](#power-and-standby), [time and
  random numbers](#time-and-random-numbers), [tests](#tests)

## The parts

- **The kernel** is one program, built for one kind of machine
  (`kernel/build.mk`). It holds the drivers, the file system, the network,
  the desktop and the remote services.
- **Programs** are static ELF files that know the kernel by its [system
  calls](manual.md#system-calls) alone: `/bin/browser`, which runs once for
  each open page, `/bin/shell`, `/bin/update`, and the
  [apps](#shell-and-apps) that Shell builds. They stand on the SDK (`sdk`):
  Newlib and part of POSIX over SOS2's own calls, which are not Linux's.
- **The bundle** holds these programs and the files they read, such as the
  fonts, the certificates, the GL library and the C headers for Shell: at
  most 128 files and 256 MiB (`engine/bundle.py`). `make engine` makes it. A
  device's image carries it compressed, as its ramdisk; expanded, it stays
  in RAM, where the kernel uses its files in place.
- **`tools/targets.py`** lists the devices with their boards, architectures
  and largest images, for the kernel's build, the packagers
  (`tools/package`), `make publish` and Update. `engine/arch.py` has each
  architecture's compiler settings.

The manual and the Rabbit2 document are in the bundle too, as the reference
of Shell's [coding agent](manual.md#coding-agent). After a change to either
run `make engine`, or the packagers and QEMU's launcher refuse the bundle.

## The start

`kernel_main` (`kernel/main.c`) first learns what the machine has: from the
device tree on ARM, from what starts the kernel on [x64](x64.md#boot) and
[x86](x86.md#its-start). The phones and the tablet then look for a [system
to try](#trying-a-system-update), before anything else runs. The screen and
the desktop come next, so that what fails later can say so. Then
`process_init` (`kernel/process/process.c`) expands the bundle into free RAM
and starts the services one after the other.

A board provides the functions and the optional drivers that
`kernel/board.h` lists. Its disk driver says how the disk is laid out
(`kernel/storage/storage.h`), a network card is a `struct net_device`
(`kernel/net/net_device.h`), a Wi-Fi radio a `struct wifi_radio`
(`kernel/wifi/device.h`), and ARM boards describe their interrupts,
registers, clock and restart in `arch/arm/arm.h`. `kernel/boot/layout.h`
says where a board's loader puts things and which RAM is free.

## The main loop

CPU 0 runs the kernel in one loop, with interrupts off. Each turn takes the
input and the calls that threads on other CPUs wait for, draws what changed
on the desktop, and gives the display, the network, the GPU, sound, the
worker and the scheduler a step (`process_step`). With nothing to do it
waits until a thread or the network needs it again, 8 ms at most. No step
may hold the loop up for long, as every page's calls wait for it: drawing a
page's frame, unmapping much memory and encoding a picture for VNC go piece
by piece, over many turns.

What has to wait, above all for a disk, runs on the **worker**
(`kernel/process/kernel_io.c`; comments also call it the service worker,
which has nothing to do with the web's): a second stack on CPU 0 that yields
to the loop, in long reads at least every 2 ms. It does one request at a
time, the processes' in turn and the kernel's own between them: files, the
start and the end of processes, updates, random numbers, the clock, the
battery, Wi-Fi, the FTP server's files, the slow start of a sound device.
Only the thread that asked waits for it. The worker copies to and from a
process's memory only between its yields, so the process's other threads may
change their mappings meanwhile. A thread that waits for a GPU's job sleeps
without the worker.

## Processes and CPUs

- A process has up to 256 threads and 544 MiB of memory, 1 GiB on the 64-bit
  systems, within the free RAM. Its role (page, app, test, Shell or Update)
  decides which calls it may make (`kernel/process`). A fault ends it alone.
  A thread gives up its CPU after 5 ms, so **CLOSE** also ends a page that
  hangs.
- arm32 runs on up to four CPUs, the others on up to eight. CPU 0 has the
  kernel's loop; the others only run threads. They handle by themselves what
  concerns the thread and its process alone: the first touch of a page, new
  mappings, waiting and waking, the clocks. For any other call the thread
  waits until CPU 0 takes it, between the steps of its loop. On a machine
  with one CPU the threads run there too, a slice a turn.
- A process's threads run side by side. To unmap, protect or give back
  memory, or to suspend a thread, the kernel waits until none of them is on
  a CPU. So these calls are costly in a page with many threads, and the
  browser's allocator keeps freed memory for itself
  (`programs/browser/main.cpp`).
- Locks are taken in one order, the scheduler's, a process's ranges, its
  page tables, the page pool's (`kernel/spinlock.h`), and none is held
  during a wait.
- A fault or panic of the kernel on any CPU stops the system on CPU 0's
  error screen.
- When the last process has ended, the free memory must be what it was after
  the start, or the kernel stops: a leak shows at once.

## Memory

- Code is read-only, and writable memory is never executable, except in the
  JIT window that pages may map: 64 MiB on the 64-bit systems and the
  heap's last 16 MiB on arm32. Stacks end
  in guard pages, and kernel faults have stacks of their own. Calls check
  every pointer of a program, and no device reads or writes a program's
  memory: drivers copy.
- On ARM the memory of programs and the kernel's code, constants and private
  data are cached. All other data of the kernel is uncached, since devices
  read some of it: a driver's static buffers need no cache maintenance, but
  what only the CPUs use, and often, belongs in the section `.cpu_private`
  (`arch/kernel.ld`). On x64 and x86 all RAM is cached.
- A mapping takes RAM, zeroed, at the first touch (`vm_fault`,
  `kernel/memory/vm.c`), so it never fails for want of RAM. A process that
  touches a page when the free RAM or its quota is spent ends, as at a
  fault. Quotas and `SYS_MEMORY_INFO` count touched pages alone. Unmapping
  1 MiB or more takes several turns of the loop, 32 pages each.
- All pages share the engine's code and constants, and pages and apps those
  of the [GL library](gpu.md#the-gl-library): in place in the bundle where
  it aligned them (`engine/bundle.py`), else in one copy
  (`kernel/process/elf_load.c`).
- The page pool takes up to 16 free stretches of RAM, 3 GiB at most and
  2 GiB on x86. On arm64 they lie below 4 GiB, on x64 and x86 below the
  programs' addresses. On arm32 the pool is one stretch of 256 to 768 MiB
  (`kernel/boot/memory.c`).
- With under 64 MiB left to it, a page has WebKit drop caches, decoded
  pictures and compiled code and collect garbage
  (`programs/browser/main.cpp`). With under 64 MiB free in the system, the
  kernel [parks](manual.md#desktop) the web page that was shown least
  recently, silent ones first, never the one on the screen nor an app
  (`kernel/desktop/page_host.c`): its process ends, its card stays.

## Storage

`sos2.storage=` chooses where files go:

| | |
| --- | --- |
| `ram` | A **RAM session**: 32 MiB until the restart. `make run`, the devices' images that run from RAM, and an installed system whose volume cannot be used. |
| `disk` | A disk for data alone: `build/disks/ARCH.img` in QEMU with `STORAGE=persistent`, or a [partition](redmi2.md#persistent-storage) of the Redmi 2 |
| `installed` | An installed system's disk. On the phones and the tablet the partition `boot` holds the system, `cache` an update until it is written, and `userdata` the files. A PC has [one partition](x64.md#install-beside-linux-and-windows), with two slots of 64 MiB for systems and then the files. For x86 it is the data disk. |

- The disk's driver tells the layout, and `kernel/storage/storage.c` lets no
  access leave the partitions named above. An error of the disk stops it
  until the next start.
- The volume is littlefs, with blocks of 4 KiB. The kernel never formats a
  disk: `tools/disk/mkfs.c` and the packagers make the volume, and the
  kernel widens it to its partition (`kernel/storage/volumes.c`).
- littlefs rewrites a file from the first byte that changes to its end, so a
  change near the start of a large file is costly: hence the browser's
  [state in RAM](#what-pages-store). SOS2's copy does it faster than the
  original (`third_party/littlefs/UPSTREAM.md`).
- Each program has a [view of its own](manual.md#files)
  (`kernel/storage/fs.c`). `/data/settings` is the kernel's: Wi-Fi, clock,
  battery, and 64 KiB in reserve, so that a full volume still takes them. No
  program sees `/system`, `/firmware`, `/bin` and `/lib/gles`.
- `/tmp` and the pages' `/session` lie in RAM, 24 MiB for all of them
  (`kernel/storage/ramfs.c`).

## Updates

An update file is a header of 4 KiB (`struct user_update_header` in
`sdk/include/user_abi.h`), with the board, the release and the image's
length and SHA-256, and the device's boot image. A release is named by its
build time in UTC and its commit, with `+` for uncommitted changes.
`make publish` puts the releases that are built on GitHub Pages, where
Update looks for the one of the board that the kernel reports.

Update and Shell hand the file to the kernel (`SYS_UPDATE`,
`kernel/system/update.c`). It stages the image in `cache`, on a PC in the
second slot, checks its SHA-256 as received and again as read back, and that
the device's loader can start it. To install it the kernel clears the first
sector of `boot`, writes the rest, reads it back and writes the first sector
last, even if Update is closed meanwhile. So an interruption never leaves a
system that starts half-written: a phone then waits in fastboot, the tablet
in download mode, and a PC's loader starts the staged system. The devices'
documents say how to go on.

### Trying a system update

An installed phone, tablet or [PC](x64.md#remote-work) can run an update for
1 to 1440 minutes before it is installed. Copy the file to `/data`, for
example over FTP, and start it in Shell, here for five minutes on a Nexus 5:

```text
kernel /data/sos2-nexus5.update 5
```

The device checks the file, stages it and restarts into it. **UPDATE** shows
which release runs.

- `kernel /data/sos2-nexus5.update` during the trial installs it, after a
  check that the file is the one on trial. Keep the device on until Shell
  says that it is done. Outside a trial the same command installs at once,
  and `reboot` starts the new system.
- `reboot`, the end of the time, a crash (after ten seconds) or a hardware
  restart returns to the installed system.
- The trial works on the usual files and settings: what it changes stays.

From a computer, with the device's name or address:

```sh
python3 -m tools.remote --host nexus5 test build/nexus5-install/sos2-nexus5.update 5
python3 -m tools.remote --host nexus5 keep
```

On the Nexus 5 and the tablet `fastboot getvar sos2-trial` says `yes` over
USB during a trial.

A PC's loader starts the staged system itself. The phones' and the tablet's
always start `boot`: before its display, its drivers and the other CPUs,
that system reads a request from the last sector of `cache`, clears it,
checks the staged image in spare RAM and jumps into it
(`kernel/boot/arm_trial.c`). The new system takes over the device tree as
the firmware completed it, with the memory and the display, so both images
must hold the same one. Its boot arguments are its own.

## Networking

- lwIP runs in the loop, with DHCP, DNS and TCP over IPv4 (there is no
  IPv6), on virtio in QEMU, a PC's Ethernet or [USB
  Wi-Fi](x64.md#its-devices) and the devices' Wi-Fi. The programs share 16
  connections, each program eight at most and fewer while many use the
  network, with a window of 128 KiB. Only the kernel's own
  [servers](#remote-desktop) listen.
- The devices share one Wi-Fi station (`kernel/wifi`), which builds and
  reads 802.11's frames and does WPA2 and WPA3. The Nexus 5's radio joins
  networks by itself and reports to it
  ([hardware](nexus5.md#loader-and-hardware)). A radio that fails starts
  again after 2, 4, 8, 16 and 32 seconds, then only for a scan or a chosen
  network. Two minutes without a failure end the count.
- TLS is the programs' own: `programs/http` has it, for Update too, and the
  HTTP client of the browser and of Shell's agent. It is Mbed TLS with TLS
  1.2 and 1.3 and Mozilla's roots (`/certs/roots.der`), and never falls back
  to HTTP.

## Desktop and input

The desktop (`kernel/desktop`; [what it shows](manual.md#desktop)) is 480
rows tall on every screen and 640 to 1152 columns wide, by the screen's
shape; a squarer or wider monitor shows bars. The top bar takes 48 rows, the
program on the screen the rest.

- Everything is drawn at the screen's own resolution, with S of its pixels
  to a side of each of the desktop's: 1.5 on the Redmi 2, 2.25 on the
  Nexus 5. No more than 1920 × 1080 pixels are drawn, which a larger screen
  shows scaled up. With `sos2.scale=1` all have the desktop's own pixels.
- A program presents what changed of its surface, and the kernel keeps the
  copy that is shown. CPU 0 draws it on the screen in bands of 65,536 pixels
  a turn, 16,384 where they are scaled up, and shows the frame once it is
  whole; until then the program's next one waits. The time a frame takes to
  the screen is measured (`display_us`), for [video](#video).
- The phones' and the tablet's panels are portrait and held sideways, so a
  framebuffer can be turned a quarter (`sdk/include/sos2/graphics.h`).
- The system's programs share the desktop's measures and colours
  (`sdk/include/sos2/desktop_ui.h`). The kernel draws text from outlines of
  DejaVu Sans Mono (`sdk/graphics/font_outlines.py` makes them), and in a
  5 × 7 bitmap font on the error screen and for small type at an S below
  1.5.
- Keys arrive as Linux's key numbers from USB (`kernel/usb`), PS/2, QEMU or
  a VNC viewer, and mean the US layout. A mouse is a finger with a wheel. A
  USB port takes one keyboard or mouse, without a hub.
- The touch keyboard, the top bar and the desktop's fields are the kernel's,
  and their input never reaches a program. A page's side bar, dialogs and
  other panels are the browser's own (`programs/browser/panels`).

## The browser

`/bin/browser` is WPE WebKit 2.54.4 in a port of SOS2's own:

| | |
| --- | --- |
| `programs/browser` | The program: its loop, windows, input, drawing, panels, network, storage and workers |
| `engine/port/webkit` | The port's own files: media, sound, WebGL, Web Crypto, the platform |
| `engine/patches/webkit.patch` | The changes to WebKit's files, listed by subject at its head |
| `engine/webkit.py`, `programs/browser/settings.cpp` | What is built and what is switched on, with the reasons |

WebKit spreads its work over processes for pages, the network, storage and
the GPU. SOS2 has one process for each page on the desktop, which does all
of it. Pages share only files.

### Pages

- **The loop** (`main.cpp`) reads the events, runs WebKit's run loop once,
  paints at most 60 times a second and waits for events: up to 8 ms, less if
  a timer of WebKit's is due, not at all while it has work. What another
  thread queues during the wait runs after it.
- **Windows** (`window.h`, `navigation.cpp`): what a script or link opens
  with an `opener` is a popup over its page, in the same process and card.
  Without one it is a new page on the desktop. Frames of all origins run in
  the page's process, where WebCore keeps them apart. The history has 50
  entries, and Back finds the last page as it was left, unless memory or
  threads ran short.
- **JavaScript** has the baseline and DFG JIT on arm64 and x64, where
  WebAssembly runs in its interpreter. arm32 has both tiers too, which
  WebKit 2.54 no longer builds for 32-bit and `engine/patches/webkit.patch`
  restores: they run only when `sos2.jsc=` turns them on, and all is
  interpreted otherwise. On x86 all is interpreted. Neither has
  WebAssembly. `sos2.jsc=` passes on JavaScriptCore's options.
- **Threads**: a page's workers and media share 220 of its 256 threads
  (`ThreadBudgetSOS2.h`), as WebKit ends the page when it cannot start one.
  102 workers run at once, and media take 76 threads at most. Without room a
  worker waits for others to end, a media file fails after five seconds, and
  an audio context stays suspended.
- **First paint**: before scripts that may run long the parser waits up to
  100 ms for a frame, a few times a load, so that what comes before them
  shows.
- **Identity**: sites get the user agent of Safari on an iPhone, on every
  device, since their mobile pages load in about half the time. Some then
  offer HLS video, which the engine does not play. YouTube gets one that
  names SOS2: with an Android WebView's its player waited for a verification
  until the video stopped (`navigation.cpp`).
- **Text** is English only, so that the system fits the Nexus 5's boot
  partition of 22 MiB: ICU's data and the DejaVu fonts are cut to it
  (`engine/icu.py`, `engine/fonts.py`). Pages bring fonts for other scripts
  and emoji. Chinese, Japanese and Korean encodings still decode.
- **Size**: arm32's build also leaves out AVIF, VP8, VP9, brotli's encoder
  and the HRTF panner's data, and compiles the parts of WebCore that matter
  less for speed with `-Os` (its `PlatformSOS2.cmake`).
- **Missing**: WebRTC, camera and microphone, speech, gamepads, WebGPU,
  XSLT, video and audio encoders, push messages, background fetch, and
  messages beside a form's invalid fields.

### Loading

- A thread of the page's own does its network (`programs/http/client.cpp`):
  it reads, decrypts and unpacks, up to 4 MiB ahead, while a script holds
  the main thread. It speaks HTTP/1.1 and HTTP/2. A body has at most 32 MiB
  unpacked, and a load two minutes, 30 seconds of them to connect.
- Six loads run at a time; the others wait in order, the next page's
  document first (`programs/browser/network`). What WebKit does in its
  network process happens here: redirects and their checks, cookies,
  `Clear-Site-Data`, and beacons and `keepalive` loads that outlive their
  document, while the page is open.
- The HTTP cache is in the page's memory: 4 MiB, 1 MiB a response, no media.
  The page's own document stays even when stale, for Back.
- A page has four WebSockets, as each holds one of its eight connections,
  with messages of up to 32 MiB. When its connections keep failing, the page
  hears of it later each time, up to 30 s, so that one that reconnects at
  once does not spin.

### What pages store

The browser's folder is `/data/browser`, which pages see as `/data`:

| Folder | |
| --- | --- |
| `saved` | The state database as last saved: packs and a manifest |
| `caches`, `opfs`, `serviceworkers` | The Cache API's responses, sites' private file systems, service workers' registrations |
| `notifications` | The answers to sites that asked to show notifications |
| `temporary` | A folder for each process: files on their way to their place, and IndexedDB's Blobs. Another page removes what an ended process left. |
| `downloads` | What pages save |
| `www` | [Files of your own](manual.md#web-pages) |

- Cookies, `localStorage` and the indexes of caches and file systems are one
  SQLite database that all pages share. It works in RAM,
  `/session/state.sqlite3`, since SQLite changes a file's first page at
  every commit. Pages lock it through the kernel (`sdk/sqlite/vfs.c`) and
  see each other's changes within 250 ms. The first page after a start takes
  it from `saved`.
- A page saves it 3 s after the last change, 30 s after the first at the
  latest, on a thread of its own (`storage/state.cpp`): the changed pieces
  of 32 KiB into a new pack, then a new manifest, by a rename. A restart or
  power loss costs those seconds. What a closed page had not saved yet,
  another open page saves, or the next one to open. A saved database of
  another format is left untouched, and what needs the database is then
  unavailable.
- `localStorage` holds 5 MiB, for one site and for all together. Of cookies
  there may be 180 a site and 1024 in all, 2 MiB together; old ones make
  room. A site's caches and private files may take a quarter of the volume,
  its IndexedDB Blobs another, and a file 32 MiB; a sixteenth of the volume,
  8 MiB at least, stays free. No site's files are removed to make room.
- IndexedDB lives in the page's memory (`storage/indexeddb.cpp`): it ends
  with the page, and other pages do not see it.
- A frame of another site gets no cookies, and its storage is kept apart for
  each site that embeds it, `localStorage` in memory alone.

### Workers

- Shared workers and `BroadcastChannel` reach the page's own windows, frames
  and workers, not other pages.
- Service workers (`programs/browser/workers`) run in the process of each
  page they control, each process with a copy of its own. Their
  registrations are files, so that a worker installed by one page controls
  the next. A new version waits until no page of its process uses the old
  one. Static routes (`addRoutes()`) that test a URL pattern never match:
  WebKit compares patterns on Apple's systems alone.
- A notification is a line in the top bar for five seconds. A tap on it
  shows the page; `notificationclick` never fires.

### Drawing

- WebKit paints with Skia on the CPU into the page's copy of its surface and
  presents what changed. A large fill, copy or drop shadow is painted in
  bands of rows by up to four of the CPUs (`SkBandsSOS2.h`), and an
  antialiased shape's edges are worked out band by band as well; the rest
  is painted by the page's main thread alone. A linear or radial
  gradient's pixels are copied from a table of its colours a span at a
  time, where the paint asks for nothing but the gradient
  (`SkGradientTableSOS2.cpp`), and a run of them that is one colour, such
  as each row of a gradient straight down or what lies past its end, is
  filled at once. A table is right to one level of 255 or, for hard stops
  and steep stretches, to 1/32 of a pixel along the gradient. An image set
  on whole pixels and not scaled, as a repeated background is, is copied a
  span at a time as well (`SkImageShader.cpp`). The other gradients and
  images go through Skia's stages. On 32-bit ARM,
  Skia is compiled with `-funsafe-math-optimizations` and the flags that
  take back all it allows but NEON's float arithmetic, which GCC otherwise
  does a lane at a time, so tiny (subnormal) floats are zero there. A GPU
  draws only
  [WebGL](gpu.md#webgl). A scroll
  moves pixels and paints what it uncovers; 150 ms after the last one the
  view is painted once more, as Skia's curves differ a little where strips
  meet.
- What CSS animates, moves or fades becomes layers, which a compositor on
  the CPU draws where they changed (`compositor.h`); so does a canvas while
  its page draws on it in every frame. They may take 24 MiB at
  the desktop's own pixels and S² times as much at a scale of S, 121 MiB on
  the Nexus 5. Beyond that, and for masks and blend modes, they are painted
  flat. A layer that is turned or scaled and then left alone is resampled
  once: the compositor keeps it as the surface shows it, in a sixth as much
  memory again at most, and draws that until the layer changes.
- A thread shows a playing video's frames while scripts hold the main thread
  (`view.h`).

### Video

The media engine is the port's
(`engine/port/webkit/Source/WebCore/platform/graphics/sos2`). FFmpeg decodes
on the CPU, each track on a thread of its own, video on up to four more.

- **Media Source** takes fragmented MP4 with 8-bit H.264 and AAC. Pages hear
  that more than 1280 × 720 (854 × 480 on the 32-bit systems) or 30 frames a
  second is unsupported, so that YouTube sends what the devices decode. A
  source buffer holds 64 MiB, 24 MiB on the 32-bit systems.
- **Files** play as MP4, WebM, Ogg, MP3, AAC, FLAC and WAV, with H.264, VP8
  or VP9, the last two not on arm32. They are read in blocks, with range
  requests (`MediaFileSOS2.cpp`); one from a server without ranges is held
  whole. A file over 32 MiB does not play, as the answer to a request may
  not be longer.
- **Playing**: a page may start a video with sound without a tap. All play
  at normal speed only.
- **Memory**: the pictures of all of a page's videos share two fifths of its
  memory, less if the rest of the page needs it. When that share runs short,
  paused videos rest first, then silent ones out of view: they close their
  decoder and keep one frame, and go on where they were
  (`MediaRendererSOS2::takeMemory()`). A 480p video takes 20 MiB at 400 CSS
  pixels wide on the Nexus 5, and 50 MiB across the page.
- **Time**: pictures follow the sound as it is heard, `display_us` early,
  and the monotonic clock where there is no sound. An element has an [audio
  stream](#audio) only while it plays; when none is left, a muted one gives
  up its own.
- **Scaling**: the decoder's thread scales pictures to the size shown and
  converts them to RGB, up to the area of 1920 × 1080. Larger ones are
  scaled on the main thread, frame by frame, which is slow.
- YouTube's **Ambient mode**, in its player's settings, animates the page
  around the video: turn it off on a slow device. For videos that may be
  embedded, [a small player page](../tests/youtube.html) avoids YouTube's
  own: copy it to `/data/browser/www/youtube.html` and open
  `https://www.sos2.local/youtube.html`.

### Audio

The kernel's mixer (`kernel/audio/audio.c`) adds the
[streams](manual.md#sound) of all programs, each at its volume, and clips
the sum. Without a working device they play on unheard, at the same rate,
since pages take their time from them.

The volume has 15 steps of 3 dB and silence. Every start sets it to 12
(-9 dB), for the tablet's headphones to 7 (-24 dB). The drivers are
`boards/qemu/sound.c`, `boards/pc/hda.c`, and `audio.c` of the
[Redmi 2](redmi2.md#sound), the [Nexus 5](nexus5.md#sound) and the
[tablet](gta7lite.md#sound).

Web Audio renders on a thread of its own, about 64 ms ahead
(`platform/audio/sos2` in the port). Its HRTF panner is silent on arm32.

## Remote desktop

The kernel starts VNC, [FTP](#file-transfer) and [Telnet](#telnet) once the
network has an address ([how to use them](manual.md#remote-access)). They
run on CPU 0 in the network's poll and share `kernel/remote/server.h`.

The VNC server (`kernel/remote/desktop.c`; RFB 3.8) shows one viewer the
desktop as it is drawn; the next viewer takes its place.

- It holds a copy of what the viewer has, 7.9 MiB at 1920 × 1080. What
  changed is compared with it in tiles of 16 pixels and captured in one go;
  all encoding reads the copy, so that a new frame never mixes into an
  update. A poll encodes for 3 ms at most.
- A scroll is sent as a copy within the viewer's picture (CopyRect), several
  that wait as one.
- It uses the first of Tight, ZRLE and Hextile in the viewer's list, else
  raw pixels. Tight sends photographs and videos as JPEG if the viewer names
  a quality and takes 24-bit colour, in pieces of up to 128 KiB. Fence,
  ContinuousUpdates and LastRect serve viewers that know them.
- Sound and the clipboard do not cross. While the screen is off, input goes
  nowhere, and the phones and the tablet drop the viewer.

For smoother video on a screen of more than 480 rows, close all programs,
choose **480p** in **REMOTE** and connect again: the Nexus 5 then draws and
sends 853 × 480 pixels, a fifth. The other button or a restart brings the
full size back.

### File transfer

The FTP server (`kernel/remote/file_server.c`; RFC 959, with EPSV, EPRT,
SIZE, REST, MLSD and MLST) takes any user name and password and four
clients, with one transfer each.

- It shows `/data` without `/data/settings` and `/data/shell/config.json`,
  `/apps`, where only projects' `src` and `data` can be written, and the
  read-only `/certs`, `/fonts`, `/audio` and `/lib/tcc`.
- Data goes over ports 40000 to 40003, or to a port of the client's, and
  only to the address that gives the commands. Transfers are binary; REST
  resumes one.
- The worker reads and writes 32 KiB at a time, between the pages' file
  calls. A client's buffer holds a whole TCP window, since lwIP offers
  refused bytes again only four times a second.
- A client is dropped after 60 s without a login and after ten idle minutes.

### Telnet

The server (`kernel/remote/telnet.c`) starts a [Shell](manual.md#shell) for
one client and refuses a second. It sees the same files as the desktop's,
and what it builds starts from the desktop's dock. It expects an ANSI
terminal of 80 × 24 characters and sends the echo itself. It asks the client
to pass on **Ctrl+S** and **Ctrl+Q**: turn software flow control off in one
that keeps them. `quit`, **Ctrl+D** on an empty line or ten minutes without
input end it, and unsaved edits are lost.

## Shell and apps

Shell (`programs/shell`) is one program with the file commands, the editor,
TinyCC, Rabbit2's compiler and prompt, and the coding agent. They share a
line editor (`sdk/terminal/readline.c`), on the desktop and over Telnet.

- A **C app** is linked against a finished runtime, `/lib/tcc/c.runtime`:
  the SDK's start code, the functions that the manual lists and the stubs of
  the GL library, at fixed addresses (`sdk/app`, `engine/shell.py`). TinyCC
  compiles the project for the addresses 16 MiB further up, and Shell adds
  these segments to the runtime's ELF (`app.c`). A **Rabbit2 app** is
  `/lib/tcc/rabbit2.runtime` with the script's bytecode and assets. Neither
  needs Shell to run.
- `build` writes two files to `bin` (`sdk/include/sos2/app_files.h`):
  `program`, the ELF followed by the version of the calls and a SHA-256, and
  `launcher`, the name and the [icon](manual.md#app-icons). The kernel
  checks both at the start and when they change, and the program again at
  each launch (`kernel/desktop/apps.c`). An app that fails the
  check has a muted icon. A new build of a running app counts once that has
  closed.
- A **test** runs a program staged in `bin` through `SYS_APP_RUN`: in a
  process with `/data` and `/tmp` in RAM, a surface that is not shown and no
  card. The kernel keeps its output and last frame and ends it in time, or
  with its Shell. TinyCC records where each line's code lies, so that a
  fault leads to the source.
- The **agent** (`programs/shell/agent`) gives the model tools for the
  project's `src` alone, never Shell's commands. It compares sources, input,
  messages and the last frame of each test with the earlier ones and stops
  after three rounds without news. A frame goes to the model once, as a PNG
  after the tools' answers, and stays out of the history. A server that
  refuses it gets text alone from then on.

## Power and standby

The power button starts and ends standby (**Machine > Power Down** in QEMU's
window, except on x64's microvm). The screen goes off and all programs stop.
The kernel's services go on, but on the phones and the tablet Wi-Fi leaves
its network until standby ends. How deep a device sleeps is in its document.

## Time and random numbers

- Timers use the kernel's clock, `time_us`, which never jumps. The loop's
  own checks take its reading at the start of a turn, `loop_time_us`
  (`kernel/platform.h`).
- The wall clock is UTC, from `time.cloudflare.com` after DHCP and every
  hour (`kernel/net/network_time.c`). With a data volume the kernel keeps
  how it relates to the device's own clock chip, which it only reads, so
  that the time is known after a restart (`kernel/system/clock.c`).
- Random numbers come from the CPU's timing jitter on the phones and the
  tablet (`kernel/system/jitter_entropy.c`), from RDSEED or RDRAND on PCs
  and v86, and from the host in QEMU. Without a source that works a notice
  says so, and pages and the network stay off. The generator is seeded
  again every 10 minutes that it was used, in standby too: a collection
  that takes tenths of a second awake takes seconds at a phone's standby
  clock, which its deadline allows for.

## Tests

| | |
| --- | --- |
| `make wpt` | The [Web Platform Tests](wpt.md) in QEMU, against a baseline |
| `python3 -m tests.arm_trials` | [Trials](#trying-a-system-update) on the phones and the tablet: small kernels with the boards' own boot code in QEMU, RAM in place of the disk. Names such as `nexus5` choose boards. |
| `python3 -m tests.vnc` | The VNC server's Tight encoder and the next tool's counter, on this computer. Needs a C compiler and Pillow. |
| `python3 -m tests.vnc_fps HOST --continuous --seconds 20` | How many different pictures a second of a playing video reach a viewer, in the middle third of the screen. It takes the connected viewer's place. Without `--continuous` it asks for each update. Needs Pillow. |

`make run RUN_ARGS='--audio wav:FILE'` records QEMU's sound.

To test the coding agent, run a server with Chat Completions, tool calls and
pictures on the computer that runs QEMU, such as llama.cpp's `llama-server`
with a vision model, and [name it](manual.md#coding-agent) in the guest as
`http://10.0.2.2:PORT/v1`. Ask for an app that draws two frames: the request
after its test holds one PNG, of the second. With a server that answers it
with HTTP 415, Shell goes on with text alone.
