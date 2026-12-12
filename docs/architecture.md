# Architecture

SOS2 is a native kernel with the desktop and drivers built in, built for one
architecture at a time: ARM32 (QEMU, the [Redmi 2](redmi2.md), the
[Nexus 5](nexus5.md)), AArch64 (QEMU, the [Galaxy Tab A7 Lite](gta7lite.md)),
[x64](x64.md) (QEMU's microvm and PCs) or 32-bit [x86](x86.md) (the v86
emulator). Apps are web pages, plus [native apps](#native-apps). The system
runs the engine, `/bin/browser`, once per open page. It also ships
[Update](#updates) (`/bin/update`) and [Shell](#shell) (`/bin/shell`).

The build links one board implementation into each kernel. Audio and networking
initialize through the board's driver entry points. Display refresh, battery
sampling, vibration and panic recovery use the operations supplied in
`include/board_drivers.h`. The storage driver declares its GPT layout, and the
shared storage code bounds I/O to those partitions. ARM boards supply their
interrupt routes, MMIO ranges, clock source and reset method through
`include/arm_machine.h`.

`tools/targets.py` defines each release's board ID, architecture
and maximum system image size. The kernel build, image packagers, publisher and
Update use these definitions. The SDK's Python and CMake builds read compiler
and linker settings from `sdk/architectures.ini`.

## Processes and CPUs

- Each page or app is a static ELF process in its own address space, with up
  to 544 MiB (1 GiB on 64-bit systems) and 128 threads, within free RAM. The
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
  GL library, `/lib/gles` ([GPU](gpu.md#the-gl-library)), by every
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
| `/bin`, `/lib`, `/fonts`, `/certs` | Read-only system resources |
| `/apps/<id>` in Shell | The project’s editable `src`, `bin` and `data` |
| `/system`, `/firmware` | The kernel's resources, hidden from programs but Shell |
| `/data/settings` in Shell | The desktop's Wi-Fi and clock settings, shared remote access password and battery count |
| `/data` | The program's persistent files |
| `/tmp` | An anonymous RAM directory private to each process |
| `/data/www` | The browser's local website, `https://www.sos2.local/` |
| `/data/saved/` | The browser's last saved cookies and web storage (packs and a manifest) |
| `/session/state.sqlite3` | The browser's live database: cookies, web storage, and the Cache API's and private file systems' indexes |
| `/data/caches/` | The Cache API's records, a file each |
| `/data/opfs/` | Each site's private file system |
| `/data/temporary/` | Browser writes staged on the data volume for atomic renames into persistent storage |
| `/data/serviceworkers/` | Service worker registrations and their scripts, a file each |

Shell sees `/data/browser`, `/data/shell`, `/data/update` and
`/data/settings`. Browser pages share `/data/browser` as their `/data`.
Update sees its own folder there, and local apps see `/apps/<id>/data`.
The kernel separates programs and WebKit separates origins. Shell and the
[file server](#file-transfer) can browse all persistent files and the boot
resources. Nothing is encrypted at rest.

| Mode | Data volume |
| --- | --- |
| RAM (`sos2.storage=ram`, the default for `make run` and `make redmi2`) | 32 MiB in RAM, until reboot |
| Persistent (`sos2.storage=disk`) | The kernel never formats the littlefs volume. It occupies `build/native-<arch>/userdata.img` in QEMU or a [dedicated partition](redmi2.md#persistent-storage) on the Redmi 2. While QEMU is stopped, `build/host/fs-image` reads and writes a program's data files and `tools/web_content.py` installs the local website. |
| Installed phones and tablet | The stock `userdata` GPT partition holds `/apps` and `/data`. The stock `cache` partition stages system updates. |
| Installed x64 PC on SATA | The existing ESP holds `EFI/SOS2/SOS2X64.EFI`. One [SOS2 partition](x64.md#install-beside-linux-and-windows) contains the system and update staging (64 MiB each), then littlefs. |
| x86 BIOS and v86 | The kernel and initrd are host files. The optional IDE disk holds one `sos2-data` partition. |

Fresh images use the `SOS2UD02` littlefs layout with `/apps`, `/data/settings` and
one directory per system program in `/data`. The kernel checks the marker
and grows the filesystem to the partition or raw disk size. An installed
system with unavailable userdata runs a RAM session. Fresh phone and
tablet installs replace Android userdata.

- Each process, including Shell and each browser tab, gets its own `/tmp`.
  Its root has no parent directory entry. The kernel frees the tree when
  the process exits. The file server has no access to these directories.
- The private directories and the browser-only `/session` share a 24 MiB
  RAM pool (`kernel/protection/ramfs.c`). Removing or replacing a RAM file
  leaves open handles usable until closed. On littlefs they fail with EIO.
- littlefs rewrites a file from its first changed byte to its end. SOS2's copy
  (`third_party/littlefs/upstream.json`) copies that tail 512 bytes at a time
  and programs whole 4 KiB blocks. The kernel caches the volume's last-read
  blocks (`kernel/protection/fs.c`).
- Cookies, web storage and the Cache API's list of caches and records live in
  one SQLite database in `/session`, since SQLite changes its first page at every
  commit. Pages share it through kernel file
  locks (`sdk/runtime/sqlite_vfs.c`), seeing each other's changes within
  250 ms. The first page after boot restores it from `/data/saved`.
  The browser creates tables only in a new, empty database. If a saved
  database has a different format or lacks required tables, the browser
  leaves it untouched and its storage features are unavailable.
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
  does, and other pages do not see them. A Blob or File value keeps its bytes
  in a file in the process's folder in `/data/temporary`.
- The Cache API keeps each response in a file of its own in `/data/caches`,
  written aside and renamed into place within the database's transaction, so
  that every page finds the caches the others fill
  (`programs/browser/web_cachestorage.cpp`). Files without a record, or
  records without a file, which a power loss between a commit and the next
  save can leave, are removed once per boot.
- A site's private file system (`navigator.storage.getDirectory()`) is a
  folder of plain files in `/data/opfs`. A writable stream writes a copy that
  replaces the file when it closes; a sync access handle writes the file in
  place. A lock keeps others out, or shares the file with locks of its own
  mode (siloed streams, read-only or readwrite-unsafe access handles); pages
  share these locks through the database
  (`programs/browser/web_filesystem.cpp`). Handles move and remove their
  entries, and pass through `postMessage()` and IndexedDB.
- Each site may use a quarter of the data volume for cached responses and
  its private file system together, and 1/16 of the volume (8 MiB at least)
  stays free for everything else; a write beyond either is refused with a
  QuotaExceededError. A file stops at 32 MiB. `navigator.storage.estimate()`
  counts web storage, cached responses, the private file system and
  IndexedDB's space; `persist()` answers yes, since SOS2 removes no site's
  data to make room.
- A response's `Clear-Site-Data` header, from a secure origin, clears what
  it names before the page sees the response, as WebKit's network process
  does (`programs/browser/web_network.cpp`): "cookies" removes its site's
  cookies; "storage" its web storage, IndexedDB databases, caches, private
  file system and service workers, in the partition of the page that asked;
  "cache" what the HTTP and memory caches keep for that partition.

## Updates

Only **UPDATE** can call `SYS_UPDATE`. It checks the system release for
the board the kernel reports, downloads the selected image from GitHub
Pages and passes it to `kernel/protection/system_update.c`. On installed
phones, tablets and x64 PCs, the kernel verifies the image in cache before
writing boot, commits its first sector last and reads the installation back.

## Networking

- lwIP provides IPv4, DHCP, DNS and TCP over virtio Ethernet (QEMU), a PC's
  Ethernet or [USB Wi-Fi](x64.md#dell-optiplex-7050), or the mobile devices'
  Wi-Fi drivers. TCP reports
  segments past a gap with SACK, so a lost Wi-Fi frame costs one resend.
  Pages only make outgoing connections. When remote access is on,
  [VNC](#remote-desktop), [FTP](#file-transfer) and [Telnet](#telnet)
  listen for incoming connections.
- The devices share one Wi-Fi station (`kernel/wifi`), which builds and
  parses 802.11 and runs WPA2/WPA3. The Nexus 5's FullMAC firmware joins by
  itself and reports through the station's FullMAC calls
  (`include/wifi_station.h`; [details](nexus5.md#loader-and-hardware)).
- HTTPS uses Mbed TLS 1.2/1.3, checking hostname, chain and date against the
  Mozilla roots (`/certs/roots.der`), with no fallback to HTTP. WebKit
  enforces CORS, CSP, mixed content and credentials, and checks each
  response and redirect against its Cross-Origin-Resource-Policy, as
  WebKit's network process does (a page patch): a nested page against its
  parent's embedder policy, a no-cors load against its own.
- HTTP/1.1 and HTTP/2 carry bodies up to 32 MiB decoded, compressed with gzip,
  deflate or brotli (`br`). As in other browsers, brotli is asked for only
  over HTTPS, an HTTP/1.1 line may end at a bare LF, and a status may be any
  three digits from 100, past 599 too. A TLS connection the server closes
  without TLS's close_notify, as many do, ends a body its close delimits; one
  shorter than its length or chunks say still fails. HTTP/2 offers each stream
  a 1 MiB window and the connection 3 MiB
  (`programs/browser/http2_session.h`). Each page reads, decrypts and decodes
  on a network thread of its own (`programs/browser/http_client.cpp`), holding
  up to 4 MiB of a response for the main thread, so sockets are read even
  during a long script.
- A response with no type, or an unknown one, takes the type its first 1445
  bytes show (the MIME Sniffing standard's rules), for pages and their
  subresources; XMLHttpRequest and `fetch()` do not sniff. A synchronous
  XMLHttpRequest holds the page's main thread until it ends, with no timeout
  of its own, as the standard has it: up to the two minutes any load may take.
  Redirects end after 20, as fetch's do, and one from HTTPS to HTTP is
  followed, as in other browsers, under WebCore's mixed-content and CORS
  rules. Request bodies may hold Blobs, and
  files a script made or a file control chose
  (`programs/browser/web_network.cpp`). A beacon, a ping or a `fetch()`
  with `keepalive` still goes out when it is cancelled before its response
  comes (its document or worker gone, or a script's abort), as WebKit's
  network process keeps it, while the page lasts, beside the page's six
  loads rather than among them. Its response's cookies and Clear-Site-Data
  apply and its body is dropped. It follows the redirects WebCore's loader
  would, one waiting for approval included, and its cookies go no further
  than its origin unless its credentials mode is `include`. A beacon or ping to
  another site that is not a simple request goes after a CORS preflight for
  the headers the page set. A user name and password
  in an address, where XMLHttpRequest's `open()` puts its own, go as Basic
  authentication from the first request. Requests say they take English
  (`Accept-Language: en-US,en;q=0.9`).
- Each page keeps an HTTP cache in memory: up to 4 MiB of responses, 1 MiB
  each, the least recently used dropped first. It decides as WebKit's own
  cache does: a response is used while fresh (`Cache-Control`, `Expires`, or
  a tenth of its age since `Last-Modified`), revalidated with its `ETag` or
  date once stale, kept per `Vary` and per site, and redirects are kept too.
  A page's document is always kept, so Back shows it without the network.
  fetch()'s cache modes (`no-store`, `reload`, `no-cache`, `force-cache`,
  `only-if-cached`) choose how a load uses it. Media is not kept.
- WebSockets (`ws:` and `wss:`, `programs/browser/web_websocket.cpp`) run on
  the same network thread: RFC 6455 with `permessage-deflate` (messages
  received compressed are inflated; those sent go uncompressed, which the
  extension allows), up to 4 a page and 32 MiB a message. TLS offers them
  HTTP/1.1 alone, as an upgrade starts in it. WebCore's handshake and frame
  code does the protocol; cookies go with the handshake and come back from
  its response. A page whose sockets keep failing to connect hears of each
  failure later than of the one before, up to 30 s, so one that reconnects
  from `onclose` does not spin. `WebSocketStream` puts the same connections
  behind a readable and a writable stream.

## Web platform

SOS2 pins WPE WebKit 2.54.4, with four patches in `tools/browser/patches/`:
`platform` (the port), `javascriptcore` (its memory), `graphics` and `page`.
Each opens with what it changes.

- **JavaScript:** the baseline and DFG JIT on 64-bit systems; the interpreter
  on ARM32 (WebKit 2.54 turned its ARMv7 JIT off) and x86. WebAssembly runs
  on the 64-bit systems alone, in its in-place interpreter: its compilers
  need FTL's B3 backend, which is not built. It checks each memory access,
  as SOS2 sends no fault to a signal handler. The boot argument `sos2.jsc=`
  passes JavaScriptCore options to every page (in QEMU,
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
- **Service workers** (`programs/browser/web_serviceworkers.cpp`): each page
  process runs WebCore's service worker server, which WebKit keeps in its
  network process, and runs each worker on a thread of its own. A
  registration is a file in `/data/serviceworkers`, written when its worker
  installs, so a worker one page installs controls the next page, in another
  process, which runs a copy of its own. Navigations and the requests of the
  pages and workers a worker controls go to it as fetch events; what it does
  not answer loads from the network. Synchronous XMLHttpRequests bypass it.
  A navigation's preload, and the network's side of a static route's race,
  load beside the fetch event, and a route to the caches reads them; routes
  that test a URL pattern do not match yet. A navigation that the network
  redirects is matched to a registration again.
  A registration's notifications (`showNotification()`) stay listed for
  `getNotifications()` in the page's process until a script closes one,
  which fires `notificationclose` in its worker. Push and background fetch
  are not offered.
- **History and windows** (`programs/browser/web_navigation.cpp`): a page
  keeps up to 50 history entries for Back, `history` and the Navigation API,
  each with all its frames, so going back from an iframe's navigation goes
  back in that iframe alone. A frame's navigation away from its initial
  blank document replaces that entry instead of adding one, as in HTML. A
  sandboxed iframe may still traverse its parent's entries, as in WebKit.
  WebKit's back-forward cache keeps the page last left, scripts' state and
  all, where WebCore's rules allow (one page, dropped under memory
  pressure), so Back shows it as it was. A link or script that opens a new
  window opens a new page on the desktop and shows it; as each page is its
  own process, `window.open()` returns `null`, as when a popup is blocked,
  and a form posting to a new window loads in its own page.
- **Features:** what WPE WebKit or Safari enables is on
  (`programs/browser/web_main.cpp`), where WebCore's defaults leave it off
  too: lazy loading, images turned as their EXIF data says, OffscreenCanvas
  (in workers too), canvas colour spaces, CSS `d`, `moveBefore()`,
  `currentCSSZoom`, a pen's altitude and azimuth, `<datalist>`, the download
  attribute, the cross-origin opener and embedder policies, and the
  Navigation, Permissions, User Activation, Compression Streams, Beacon, Media
  Capabilities, Media Session, Fullscreen, Web Audio, WebCodecs, Gamepad and
  Async Clipboard APIs. So are scoped custom element registries, which Safari
  ships and WebKit enables on Apple's systems alone, Observables, which
  WebKit marks as testable, and other features WebKit has written and keeps
  off: reflection of ARIA's keyword attributes, `color-layers()`, `ident()`,
  `random-item()`, the canvas's `beginLayer()`, a shadow root's
  `referenceTarget`, `@font-face`'s metric overrides, `overflow-clip-margin`,
  `popover="hint"`, `import defer`, WebAssembly's ES module integration and
  its JS types.
  `moveBefore()` keeps a node's state (an iframe's page, a playing video, the
  focus) within one tree scope, for text, comments and elements that track
  nothing else, such as iframes, media, canvases and plain containers; other
  moves remove and insert the node, as `insertBefore()` does, since WebKit's
  move left forms, selects, image maps and pictures behind. Screen Orientation
  reports landscape-primary, which a lock may ask for and no other. A switch
  (`<input type=checkbox switch>`, as in Safari) is painted by the port in the
  Adwaita theme (`platform/graphics/adwaita/SwitchAdwaita.cpp` in the WebKit
  port), which paints none. Compression streams take brotli too, as WebKit's
  do on Apple's systems alone: DecompressionStream with the decoder the
  browser links for `br` responses, CompressionStream with brotli's encoder on
  the 64-bit systems (ARM32 leaves it out, for the phones' boot partitions).
  Fullscreen fills the page's view between the bars. A form with invalid
  fields does not submit; the first takes the focus, with no message.
- **Date, time and colour controls:** a date, time, date-and-time, month or
  week control is a row of fields, as on a Mac; the week control, which
  WebKit lacks, follows Chrome's. Digits from the keyboard fill the field in
  focus, and `/`, `-`, `:` or an arrow moves to the next. A colour control
  opens the browser's own panel over the page's view, the control's
  suggestions and 72 swatches (`programs/browser/web_picker.cpp`). A tap on
  a text field in focus, or on its arrow, lists the field's `<datalist>`
  suggestions that match what is typed, in a panel of its own. A `<select>`
  opens WebKit's menu in the page, its rows tall enough for a finger.
- **Dialogs, files and downloads** (`programs/browser/web_picker.h`,
  `web_downloads.h`): `alert()`, `confirm()`, `prompt()` and the question
  before a page with unsaved changes goes are the browser's own panels over
  the page's view; the script waits for the answer, and nothing else of the
  page runs meanwhile, as in WebKit. A file control's chooser lists the file
  system as the page sees it, from `/data`, the browser's own folder
  (`/data/browser` in Shell); `webkitdirectory` takes a folder's
  files. What a page saves rather than shows (a link's download attribute,
  an attachment, a type the browser cannot show) is written to
  `/data/downloads` as it arrives, up to 32 MiB; the top bar says when it
  ends or fails.
- **Notifications** (`programs/browser/web_notifications.h`): a page asks
  once an origin, with the browser's Allow and Block question; the answers
  are kept in `/data/notifications`. A notification, a page's, a worker's or
  a service worker registration's, shows as the page's line in the top bar,
  which a tap turns into the page; `notificationclick` never fires.
- **Web Crypto** (`crypto.subtle`, in
  `tools/browser/native-port/Source/WebCore/crypto/sos2`): the algorithms of
  WebKit's other free ports, on Mbed TLS, which the browser links for TLS:
  SHA-1 and SHA-2, HMAC, HKDF, PBKDF2, AES-CBC, -CTR, -GCM and -KW, RSA
  (PKCS #1 v1.5 signatures, PSS and OAEP), and ECDSA and ECDH on P-256,
  P-384 and P-521. Ed25519 and X25519 use a small implementation of their
  own, after TweetNaCl. So do the secure curves' Ed448 and X448 and most of
  the modern algorithms: SHA-3, cSHAKE, TurboSHAKE, KangarooTwelve, KMAC,
  Argon2, and AES-OCB on Mbed TLS's AES; ChaCha20-Poly1305 is Mbed TLS's.
  Keys pass through `postMessage()` and IndexedDB.
- **Gamepads:** the Gamepad API reads the USB pads the kernel keeps
  ([Desktop and input](#desktop-and-input)), every 8 ms while the page uses it
  and is on screen
  (`tools/browser/native-port/Source/WebCore/platform/gamepad/sos2`). Pads
  plugged in before the page looks show after a button press, as in Chrome.
  XInput pads and a few known ones have the standard layout; others list their
  axes and buttons in their report's order. Nothing rumbles: a pad's
  `vibrationActuator` lists no effects.
- **Not available:** IPv6, WebRTC and the camera and microphone, speech,
  WebGPU, XSLT, video and audio encoders, and on ARM32 AVIF images (libavif
  over dav1d elsewhere) and WebAssembly, which x86 lacks too.
- **Tests:** `make wpt` runs about 18,500 [web-platform-tests](wpt.md) in
  QEMU against a baseline in the repository.
- **Identity** (`programs/browser/web_navigation.cpp`): sites see Safari on
  an iPhone, so they send mobile pages; some offer HLS video, which the engine
  does not play. YouTube sees an Android WebView, which needs no attestation:
  its stream protection stops unattested players after about a minute. A
  Chrome identity fails Google's robot check.
- **Text:** FreeType, HarfBuzz and ICU, with DejaVu Sans, Serif and Sans Mono.
  HarfBuzz shapes text, so it is kerned and ligated as on WPE, icon fonts
  that name their glyphs with ligatures included. A page's own fonts load
  as TrueType, OpenType, WOFF or WOFF2. FreeType unpacks WOFF2 with brotli,
  once per font, so a variable font's instances share one copy
  (`tools/browser/native-port/Source/WebCore/platform/graphics/sos2/WOFFFileFormatSOS2.cpp`);
  they follow weight, width, slant, optical size and
  `font-variation-settings`. SOS2 is English only: ICU's data keeps English
  (`tools/build_native_runtime.py`), DejaVu keeps upright Latin, Greek and
  common symbols (`tools/browser_fonts.py`). WebKit slants the upright faces
  for italics. Pages need to supply their own fonts for color emoji and
  other scripts. Chinese, Japanese and Korean legacy encodings still decode, and
  ISO-8859-16, which ICU's data lacks, decodes from WebKit's own table.
- **Size** matters most on the Nexus 5 with its 22 MiB boot partition.
  The engine uses position-dependent code and defaults to `-O2`. On ARM32
  WebCore keeps the HTML, DOM, CSS, style, layout, rendering and page
  source groups at `-O2` to limit the cost of parsing and laying out pages.
  Other WebCore code uses `-Os`. WebCore also omits asynchronous unwind
  tables, which can make native stack traces less complete
  (`tools/browser/native-port/Source/WebCore/PlatformSOS2.cmake`).
  JavaScriptCore uses `-Os` only for its debugging and profiling tools.
  Branch filters make the engine's and GL library's call targets absolute
  before compression (`include/boot_bundle.h`).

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
| Desktop | SOS2 when space allows, **WI-FI**, **REMOTE**, **UPDATE**, status, UTC time and battery |
| Wi-Fi or Remote | SOS2, **Home**, the time and the battery |
| Page or app | **Close**, **Home**, the title, the time and the battery |

- Browser pages and nearby Wi-Fi networks use two columns at every screen
  width. The desktop shows six browser cards per page in three rows below
  the address field and **OPEN**. The app dock below the cards holds ten
  projects per page. The Shell dock at the bottom shows up to nine numbered
  sessions per page followed by **+** to start another. A green bar marks
  running programs, including **UPDATE**.
- The browser list, both docks and nearby Wi-Fi networks each have their
  own `<` and `>` buttons. The buttons are 36 pixels wide and span the full
  height of the card grid or dock. They dim at the ends of the list.
  A vertical drag or mouse wheel over the browser cards also turns the page.
- The top bar reserves at least 35 small characters for each status line.
  On narrow displays the SOS2 label disappears and the buttons shrink as
  needed. The last three lines show storage, warnings and action results.
- The desktop, Wi-Fi, Remote and Update share the layout and button drawing in
  `include/desktop_ui.h`. Side margins are 16 pixels. Standard controls are
  36 pixels high, with 6 pixels between controls and 12 between groups. Standard
  buttons span 104 pixels and wide ones 214. Update shows the running and
  available releases to the left of its actions. The progress bar and
  status message span both columns.
- A web page has a side bar on the left, 48 pixels wide, with three square
  buttons for Back, Refresh and Copy. Back dims when there is nowhere to go
  back to. Copy dims while nothing is selected. The browser
  program draws the bar into its surface and takes its taps
  (`programs/browser/web_bar.h`); the kernel knows nothing of it, and of a
  page's history only the address shown. The page lays out to the bar's
  right. Apps have the whole surface.
- A page's notification or a finished download shows its line in the top
  bar for five seconds, in green, in place of the title or the desktop's
  status lines; a tap on it shows that page (`SYS_BROWSER_NOTICE`).
- **Home**, or a Home key (Alt+Home in QEMU), shows the desktop. Nothing
  handles a Back key: Back is a button where there is somewhere to go back
  to, in a web page's side bar and on a Wi-Fi network's page.
- The touch keyboard leaves 218 rows of the surface in view. Paste sits
  beside Hide and dims when the clipboard is empty. It sends one Ctrl+V
  press and release to the focused program or desktop field. The address
  and Wi-Fi password fields accept the first line of printable ASCII and
  leave the field unchanged if the line is invalid or too long.
- Dragging scrolls; a move of up to six pixels is a tap. A finger held still
  on a page for half a second selects the word under it, and moving it then
  extends the selection by words; its release clicks nothing. A double tap
  selects a word, a triple tap its paragraph. On the phones, buttons and keys
  give a 15 ms buzz (`kernel/protection/haptics.c`).
- The browser's Copy button and Ctrl+C write the selection to the system
  clipboard. Pages and native apps share UTF-8 text through
  `SYS_CLIPBOARD_WRITE` and `SYS_CLIPBOARD_READ`. Other types stay in the
  page. A page's script can write text through the Async Clipboard API.
  WebKit denies direct script reads and handles user-initiated paste in
  the focused field.
- Pages get touchstart, touchmove and touchend as from a phone's browser,
  then a tap's mouse events and click (`programs/browser/web_input.cpp`).
  Cancelling touchstart, or touchmove before the drag scrolls, keeps it from
  scrolling; cancelling touchstart or touchend drops the click.
- Taps on the top bar, keyboard and desktop stay in the system UI.
  A page receives key events only while it has focus. Input for desktop
  fields, including Wi-Fi passwords, stays on the desktop.
- USB keyboards, mice and gamepads work on every device
  (`kernel/usb/hid.c`): on a PC's xHCI ports, on the phones through a
  micro-USB OTG adapter (their ChipIdea controllers as EHCI hosts,
  `kernel/usb/ehci.c`), and in the tablet's USB-C port. The mouse acts as a
  finger and its wheel scrolls, with an arrow drawn over the screen
  (`kernel/cursor.c`). Up to four gamepads, HID ones and Xbox 360 pads
  (XInput), go to the page or app on screen (`SYS_GAMEPAD_READ`); Xbox One
  and later pads, which need transfers to the pad, do not work. A port
  takes one device, without hubs; why one fails shows in the status lines.

## Remote desktop

SOS2 starts VNC, [FTP](#file-transfer) and [Telnet](#telnet) at boot.
Open **REMOTE** on the desktop to see their shared IP address and password,
each service's ports and the addresses of connected clients. **TURN OFF**
disconnects everyone and disables all three services for this boot.
**TURN ON** starts them again.

All three services accept connections from any IPv4 client that can reach
the device, including clients on other subnets. Limit access to trusted
networks with your router or firewall. Keep these ports off the public internet.
VNC uses DES for authentication and sends the session unencrypted. FTP and
Telnet send the password in plain text. A wrong password on any of
the services pauses new password checks on all three for two seconds.

One VNC viewer, four FTP clients and one Telnet Shell can use the same
device at once. The VNC server (`kernel/net/remote_desktop.c`, RFB 3.8 on
TCP port 5900) replaces the active viewer when another authenticates.

- The viewer's mouse button is a finger and its wheel scrolls. It sends
  characters, which become the US layout's keys.
- On first use, SOS2 generates eight random capital letters and digits. With
  persistent storage it saves them before accepting a viewer and reuses them
  on later boots (`/data/settings/vnc` in Shell, which shows each volume from
  its root); a RAM session keeps them
  until shutdown.
- The kernel keeps a copy of what the viewer has, 1.6 MiB at 16:9 while one
  is connected, and sends the 16-pixel tiles that differ from it, where the
  display's damage says to look, at most 64 a loop turn. A page's scroll goes
  as CopyRect. Tiles go as Hextile or raw, in the viewer's pixel format: the
  desktop at rest takes 13 KB, a wheel step down an article about 20 KB.
- No sound or clipboard crosses; files go by [FTP](#file-transfer). While
  the screen is off the viewer's input goes nowhere, and the phones and the
  tablet drop the viewer, as their Wi-Fi leaves the network in standby. In
  v86 no viewer reaches it: its network card ends at a proxy.

For QEMU, pass one or more options in `RUN_ARGS` to `make run`,
`make x64-run` or `make x86-run`. Each forward listens only on localhost.

| Option | Service in the guest |
| --- | --- |
| `--remote-port 5900` | VNC on port 5900 |
| `--files-port 2121` | FTP on port 21, with data ports 40000–40003 unchanged |
| `--telnet-port 2323` | Shell on port 23, reached with `telnet 127.0.0.1 2323` |

`make run` and `make x86-run` also accept `RUN_ARGS='--remote PASSWORD'`.
This sets a password for that boot (`sos2.remote=PASSWORD`) and enables
all three forwards with the host ports above unless overridden.

### File transfer

The kernel's FTP server (`kernel/net/file_server.c`, RFC 959 on TCP port
21, with RFC 2428's EPSV and EPRT and RFC 3659's SIZE, REST, MLSD and MLST)
is on while the remote desktop is and takes its password, with any user
name: `ftp://ADDRESS/` in a client such as FileZilla, or
`curl -u sos2:PASSWORD ftp://ADDRESS/data/`.

- The file server exposes the persistent `/data` and `/apps` trees. The
  system resources, boot files and app binaries are read-only. Neither
  `/tmp` nor the browser session has a global path.
- Up to four clients at a time, each with one transfer. Transfers are
  binary (TYPE A sends the bytes unchanged). Passive mode listens on port
  40000 plus the session's number (40000-40003). In both passive and
  active mode, the data connection must use the same client IP address
  as the control connection. REST resumes uploads and downloads, APPE
  appends, and ABOR stops a transfer.
- The file work runs 32 KiB at a time on the service worker, between pages'
  file calls, so a transfer never holds them up for long. A logged-in client
  holds 128 KiB, a TCP window, for its transfers.
- A client is dropped after 60 s without logging in, after 10 minutes idle,
  and as a viewer is: when the network or the remote desktop goes off, and
  in standby on the phones and the tablet.

### Telnet

Run `telnet ADDRESS` and enter the password at the prompt. The server
(`kernel/net/telnet.c`, TCP port 23) runs a separate [Shell](manual.md#shell)
with its own working directory and private `/tmp`. It has the same access
to persistent files as the desktop Shell, including app binaries and
system settings. You can edit and build projects while someone uses the
desktop. Launch built apps from the dock.

- The Telnet Shell is separate from the desktop's Shell dock. Its client
  appears on **REMOTE**. The server refuses a second connection while the
  first is open, including during login.
- Use an 80×24 ANSI terminal. The server handles [Telnet](https://www.rfc-editor.org/rfc/rfc854.html)
  with [server echo](https://www.rfc-editor.org/rfc/rfc857.html) and asks
  clients to [disable flow control](https://www.rfc-editor.org/rfc/rfc1372.html)
  so **Ctrl+S** and **Ctrl+Q** reach the editor. Disable software flow control
  in your client if it intercepts those keys. The session is text only.
- Type `quit` or press Ctrl+D at the Shell prompt to disconnect.
  Login expires after 60 seconds. The session ends after ten minutes
  without input, on disconnect, or when the network or remote access
  turns off. Unsaved edits are lost.

## Video

- Pages play video through Media Source Extensions: fragmented MP4 with
  H.264 (8-bit Baseline, Main or High) and AAC (LC or HE), at a rate of 1.
  Pages are told that video above 1280×720 (854×480 on ARM32) or 30 frames
  per second is unsupported, so YouTube picks what the device decodes. Each
  source buffer keeps at most 64 MiB (24 MiB on ARM32).
- A media file as a video or audio element's source plays too: MP4, WebM,
  Ogg, MP3, AAC, FLAC or WAV, with H.264, VP8 or VP9 video and AAC, MP3,
  Opus, Vorbis, FLAC or PCM sound. The ARM32 build omits VP8 and VP9 to
  keep the boot image small. FFmpeg's demuxers read a file
  from a cache of 64 KiB blocks that WebCore's loader fills ahead of them,
  with range requests where playback jumps, so that a long file is never
  held whole (`MediaFileSOS2.cpp`).
- A `<track default>` of subtitles or captions shows over its video, as in
  other browsers, and so do subtitles in the reader's language under sound
  in another (`web_main.cpp`); WebCore's own preferences show forced
  subtitles alone. Cues show from the first play or seek on, as HTML has
  it (a page patch).
- The media engine decodes each track on its own thread with FFmpeg
  (`tools/build_native_render.py`, LGPL 2.1); H.264 uses up to four more
  threads. Decoders hold about three seconds of samples (four of AAC).
  WebCodecs' decoders are the same; it has no encoders. Source:
  `tools/browser/native-port/Source/WebCore/platform/graphics/sos2`.
- Decoder threads scale each frame to its shown size and convert it to RGB,
  so the compositor copies it unscaled. Frames shown above 1280×720 keep
  their size and are scaled on the page's main thread.
- Each media element with sound plays through an [audio stream](#audio) of
  its own, from when it loads until it goes; an audio context has one while
  it makes sound. With all of the system's streams open, an element plays
  unheard, on monotonic time. Playback may start, with sound, without a
  tap.
  Frames follow that stream as heard, or monotonic time without sound, taken
  `display_us` early so that picture and sound match. A seek drops the
  sound the stream holds (`SYS_AUDIO_FLUSH`), so playback goes on from the
  new time at once. The element's volume and mute set the stream's
  (`SYS_AUDIO_VOLUME`), which reaches the sound already queued.

## Audio

- A page or app opens output streams (`SYS_AUDIO_OPEN`) of 16-bit stereo
  at 48 kHz, 32 in all. Writes never block: the kernel queues up to 0.5 s
  per stream. The mixer (`kernel/audio/audio.c`) sums the streams, each
  at its own volume, and saturates the total. Without a working audio
  device, streams play silently at the same rate.
- `played - latency` counts the frames heard: the clock video follows.
  `display_us` is the average time from a page's present to the display
  showing it.
- Web Audio renders on a thread of its own, about 11 ms at a time, keeping
  its stream about 64 ms ahead
  (`tools/browser/native-port/Source/WebCore/platform/audio/sos2`). A
  context opens its stream only while it is heard and keeps time without
  it. `decodeAudioData()` reads what media files carry, and the analyser's
  and convolver's transforms are FFmpeg's. The HRTF panner is silent on
  ARM32 because the compact build omits its impulse responses.

| Machine | Output | Driver |
| --- | --- | --- |
| QEMU | virtio-sound | `kernel/audio/virtio_snd.c` |
| Redmi 2 | Loudspeaker, mono | `boards/redmi2/audio.c` ([details](redmi2.md#sound)) |
| Nexus 5 | Loudspeaker, mono, through the audio DSP | `boards/nexus5/audio.c` ([details](nexus5.md#sound)) |
| Tablet | Speakers, or headphones in its jack | `boards/gta7lite/audio.c` ([details](gta7lite.md#loader-and-hardware)) |
| PC | HD Audio | `boards/pc/hda.c` ([details](x64.md#its-devices)) |

Keyboard volume keys and the devices' own buttons adjust the same mixer
level (`audio_volume_step`, `audio_mix_volume`). The tablet keeps separate
levels for its speakers and headphones. `make run` plays through
PulseAudio or PipeWire when one runs; `RUN_ARGS='--audio none'` leaves the
device out, and `'--audio wav:FILE'` records it.

## Shell

`make fetch` retrieves the pinned TinyCC source. `make engine` builds
`/bin/shell` and the target's read-only headers and runtimes under `/lib/tcc`
(`tools/build_native_shell.py`). Each Shell starts in `/data/shell` and
has its own `/tmp`. It can edit project files, including the contents of
`/apps/<id>/bin`, which FTP exposes read-only. Shell handles file commands,
editing, C compilation and the Rabbit prompt in one process. The system
update carries the executable and headers. See [Shell commands](manual.md#shell).

## Native apps

Each project has a directory in `/apps` named by its ID. `create ID` creates
empty `bin` and `data` folders and a `src` folder containing only `app.json`
with the display name and icon. `build ID` looks for exactly one of
`src/main.c` and `src/main.ra` and produces a static ELF for the current CPU.
TinyCC compiles the project's C sources and links them against a prelinked
SDK runtime. For [Rabbit](rabbit.md), Shell packages the parsed script and
its imports alongside the interpreter. Both launch independently of Shell.

Shell writes two ordinary files in `bin`. The `program` file holds the
ELF followed by its ABI and SHA-256 digest, which travel with the file
when it is copied. The three lines of `launcher` contain the filename
(`program`), display name and icon character. Shell's file commands apply
to both. The file server has read-only access to the build.

The [dock](manual.md#building-and-installing) lists every project directory
with a valid ID, sorted by ID, ten per page. The dock always reserves ten
slots between the narrow `<` and `>` buttons, even when empty. Both docks
use the same tile widths. The gaps narrow from six pixels to as little as
four on the smallest screens to fit ten 48-pixel icons. Each button dims
when there is no page in that direction.
File changes refresh the affected entries. The kernel checks the launcher,
ABI, hash and ELF before enabling an icon and checks the program again on
launch. A missing or invalid build leaves a muted icon that ignores taps.
While an app runs, its icon returns to the running instance. The dock picks
up replacements and removals when the process closes.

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
