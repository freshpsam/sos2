# Manual

How to use SOS2, how to write apps for it, and its system calls. How it
works inside stands in [Architecture](architecture.md), and how to build,
install and update it on a device in
[the device's document](../README.md#documentation).

- [Using SOS2](#using-sos2): the desktop, web pages, keys, Wi-Fi, remote
  access, updates and boot arguments
- [Writing an app](#writing-an-app): [Shell](#shell) and its
  [coding agent](#coding-agent), an app's files,
  [building](#building-and-installing), and what a C app can call, from
  [the C library](#the-c-library) to [OpenGL ES](#sos2glesh);
  [Rabbit2](rabbit2.md) has a document of its own
- [System calls](#system-calls): what is beneath the libraries

# Using SOS2

## Desktop

Below the top bar the screen shows the desktop, or one web page, app or
Shell. The others keep running.

| On the desktop | |
| --- | --- |
| Address field, **OPEN** | Open an address in a new page. One without `http://` or `https://` gets `https://`. |
| Cards | The open pages, six in view. A tap returns to one. |
| App dock | The [apps](#an-apps-files), ten in view. A tap starts one or returns to it. A green bar marks those that run; a muted icon has no working build. |
| Shell dock | The open [Shells](#shell), nine in view, and **+** for another. |
| `<`, `>` | Turn the pages of a list, as the wheel over it does, or a vertical drag over the cards. |
| Top bar | **WI-FI**, **REMOTE** and **UPDATE**. At the right the load of the CPUs and the RAM in use (red from 90 %), date and time in UTC, and the battery: green on a charger, with a plus sign while it charges, and red at 15 % or less. |

- Over a page, app or Shell the top bar has **CLOSE**, which ends it, and
  **HOME**, which leaves it running.
- For five seconds the top bar shows in red what failed, where a tap
  dismisses it, and in green what a page announces, its notifications and
  downloads, where a tap shows the page. What failed in standby shows once
  the screen is back on.
- With less than 64 MiB of RAM free, the web page shown least recently gives
  its memory back, silent pages first. Its card dims, and opening it loads
  the page again.
- The power button turns the screen off and freezes all programs
  ([standby](architecture.md#power-and-standby)); pressed again, it wakes
  them.

## Web pages

The bar at the left of a page has buttons for Back, Refresh and Copy, which
takes the selected text. A window that a page opens lies over it, in the
same card; two more buttons then switch to the next window and close the one
in front.

- Dragging scrolls. A finger held still for half a second selects the word
  under it, and moving it on extends the selection by words. A double tap
  selects a word, a triple tap a paragraph.
- Downloads go to `/data/browser/downloads`, as Shell and FTP see it: up to
  32 MiB and two minutes each, while their page is open. A page that asks
  for a file starts in this folder.
- `https://www.sos2.local/` shows the files in `/data/browser/www`, up to 8
  MiB each, and for a folder its `index.html`.

## Keyboard and clipboard

USB keyboards and mice work on every device. A mouse acts as a finger.

| Keys | |
| --- | --- |
| **Alt+Home**, or a Home page key | The desktop |
| **Ctrl+L** | The desktop, with the address field open |
| **Ctrl+Tab** | The next open page, app or Shell |
| **Ctrl+W** | Close the one on the screen |
| Volume keys, also a device's own | The volume, shown for two seconds in the battery's place |
| **Ctrl+A**, **C**, **X**, **V**, **Z** in a page | Select all, copy, cut, paste, undo. **Ctrl+Shift+Z** or **Ctrl+Y** redoes. |
| **Ctrl** with an arrow, **Home** or **End** in a page | Go by words, or to the start or end of the text; with **Shift** too, select on the way |

The touch keyboard comes up for a text field or a prompt and covers the
lower half of the screen. **HIDE** puts it away until a tap on the field.
**PASTE** types what was copied last, in whatever program. A prompt and the
desktop's fields take only its first line, in ASCII.

## Wi-Fi

**WI-FI** and then **SCAN NETWORKS** lists the networks in reach. Tap one,
type its password and tap **CONNECT**. SOS2 keeps one network, stored once
it has connected, and joins it by itself from then on. Its card stands first
and leads to its password and **FORGET**. A
[RAM session](architecture.md#storage) keeps it until the restart. The
device's document says what its radio can join.

## Remote access

Once the device has a network address, SOS2 serves these by itself. None
asks for a password or encrypts. **REMOTE** shows the address and who is
connected.

| Service | TCP port | |
| --- | --- | --- |
| [VNC](architecture.md#remote-desktop) | 5900 | The screen, for one viewer, such as `xtightvncviewer -encodings tight -quality 4 ADDRESS:0` |
| [FTP](architecture.md#file-transfer) | 21 | The files in `/data` and `/apps`, for four clients, such as `curl ftp://ADDRESS/data/` |
| [Telnet](architecture.md#telnet) | 23 | A [Shell](#shell), for one client: `telnet ADDRESS` |

`make run RUN_ARGS=--remote` puts QEMU's at this computer's ports 5900, 2121
and 2323.

## Updates

On an installed system, **UPDATE** and then **CHECK FOR UPDATES** finds the
newest release, **INSTALL SYSTEM** downloads and writes it, and **RESTART**
starts it. Keep the device on meanwhile. Shell's [`kernel`](#shell) installs
an update file, or [tries it](architecture.md#trying-a-system-update) first.
A system that runs from RAM, in QEMU or in v86 is replaced from outside: see
its document.

## Boot arguments

The kernel takes these from its command line, which QEMU's launcher or the
device's boot image holds, and ignores all others.

| Argument | |
| --- | --- |
| `sos2.storage=` | Where files go: `ram`, 32 MiB of it until the restart, `disk`, a data disk (the default), or `installed`, the installed system's [volume](architecture.md#storage) |
| `sos2.scale=` | The screen's pixels to a side of each of the desktop's: `native` (the default), as many as there are, or a number with up to three decimals. Below the screen's own (1.5 on the Redmi 2, 2.25 on the Nexus 5) the desktop and its pages draw fewer pixels, in less time, and the screen shows them enlarged and softer: at 1.25 the Redmi 2 draws 600 rows for its 720. QEMU's launcher has `--scale`, `make` for a device `DEVICE_SCALE=`. |
| `sos2.jsc=` | JavaScriptCore's options for pages, separated by commas, such as `useJIT=false`: at most 127 characters. On arm32 the JIT is off without `useJIT=true`, which comes first; `useDFGJIT=true` adds the DFG tier, `useRegExpJIT=true` compiles regular expressions and `forceICFailure=false` lets property caches install their fast paths. The launcher has `--jsc`, `make` for a device `DEVICE_JSC=`. |
| `sos2.open=` | An address to open once the network is up, and again whenever its page closes |
| `sos2.test-host=` | The IPv4 address of every name under `.test` |
| `sos2.wifi-country=` | The [Nexus 5's](nexus5.md#wi-fi) Wi-Fi country, from `NEXUS5_WIFI_COUNTRY=` |
| `sos2.trial=` | A PC's [trial](architecture.md#trying-a-system-update), from its loader |

An argument given twice stops the start with a message, as does a wrong
value for the storage, the scale, the address to open or the test host.

# Writing an app

Apps are written in C or [Rabbit2](rabbit2.md) and built in Shell, on the
device.

## Shell

Each tap on **+** in the Shell dock opens another Shell, with a current
folder and a `/tmp` of its own; [Telnet](architecture.md#telnet) opens one
from another computer. Shell starts in `/data/shell` and sees all of `/data`
and `/apps` but the kernel's settings. Quote a path with spaces, as in
`mkdir "my project"`. There are no wildcards or redirections.

| Command | |
| --- | --- |
| `ls [DIR]`, `cd [DIR]` | List a folder, or go to one. `cd` alone goes to `/data/shell`. |
| `mkdir DIR`, `rmdir DIR` | Create a folder, or remove an empty one. |
| `edit FILE` | Edit a text file up to 32 KiB; a missing one is created at once. |
| `rm FILE`, `cp FROM TO`, `mv FROM TO` | Remove, copy or move a file. `mv` also moves folders, within a volume. `TO` must be a new name. |
| `create ID` | Create the [project](#an-apps-files) `/apps/ID`. |
| `build ID` | [Build and install](#building-and-installing) it. |
| `test ID [INPUT]` | [Test](#testing-an-app) its sources without installing them. |
| `agent ID` | Have a [coding agent](#coding-agent) write it. |
| `delete ID` | Delete the project, with its sources and the app's data. |
| `rabbit2` | The [Rabbit2](rabbit2.md) prompt, in this folder. |
| `df [PATH]` | Free and total space of the volume a path is on; at `/`, of the data volume. |
| `kernel [FILE [MINUTES]]` | Install a system update file, or [try it](architecture.md#trying-a-system-update) for 1 to 1440 minutes. Alone, show the running release. |
| `log [prev]` | On a PC, the log of this start or of the one before. |
| `help`, `reboot`, `quit` | List the commands, restart the device, close this Shell. |

The prompts of Shell (the current folder and `>`), the agent (`agent>`) and
Rabbit2 (`rabbit2>`) share these keys.

| Keys | |
| --- | --- |
| **Up**, **Down**, or **Ctrl+P**, **Ctrl+N** | Older and newer entries: the last 32, up to 64 KiB. **Down** past the newest brings the draft back. |
| **Left**, **Right**, or **Ctrl+B**, **Ctrl+F**, or a tap | Move the cursor |
| **Home**, **End**, or **Ctrl+A**, **Ctrl+E** | Go to the start or end |
| **Ctrl+U**, **Ctrl+K** | Delete to the start or end |
| **Ctrl+W** | Over Telnet, delete the word before; on the desktop it [closes Shell](#keyboard-and-clipboard) |
| **Ctrl+C**, **Esc** | Discard the input |
| **Ctrl+D** | Leave the agent or Rabbit2, as `:quit` does, or Shell |
| **Page Up**, **Page Down**, a swipe, the wheel | Look through the last 1,024 rows; a tap or typing returns. Over Telnet the terminal has its own. |

In the editor, **Ctrl+S** or **SAVE** saves, and **Ctrl+Q** or **QUIT**
leaves, the second time without saving. Pasting inserts all lines there.

## Testing an app

`test ID` builds the sources and runs them once, in a process of its own
with an offscreen surface. The app can read `INPUT` as a line, as in
`test hello "Ada Lovelace"`, and then finds the end of its input. **Ctrl+C**
stops the run.

Shell shows the exit status and what the app printed, of more than 8 KiB the
first 6 and the last 2. A fault shows the instruction's address and the
memory address, and for C the nearest source line; a Rabbit2 error shows its
stack trace.

A test starts with empty `/data` and `/tmp`, in RAM. It has no network,
sound, clipboard, input events or GPU. It ends after three seconds. An app
that has drawn and is then still drawing or waiting for events has passed:
try the rest in the installed app.

## Coding agent

The agent writes, builds and tests a project with a language model. Name it
in `/data/shell/config.json`:

```json
{
  "agent": {
    "api_base": "http://10.0.2.2:8080/v1",
    "model": "my-model"
  }
}
```

- `api_base` is the address, with the version, of a server with OpenAI's
  Chat Completions and function calling. Shell adds `/chat/completions`. The
  one above is a server on the computer that runs QEMU.
- `model` is the server's name for the model. One that takes pictures also
  sees what an app draws.
- `"api_key": "KEY"`, for a server that needs one, goes along as a bearer
  token, over `https` only. The file is plain text. FTP does not show it.

`agent hello` opens the project, or creates it with the first request. A
request is one line of up to 4,096 characters:

```text
agent> Make a Rabbit2 app that shows a counter and a button to increment it.
agent> Check the screenshot. Are the counter and the button fully visible?
agent> Keep the count in a file so that it survives closing the app.
agent> :quit
```

- The model can list, read and change the text files in the project's `src`,
  up to 32 KiB each, build it, run it with input of up to 1,024 bytes, and
  read this manual's chapters on C apps or [Rabbit2's](rabbit2.md). It has
  no other commands. The server gets the requests, the files read, the
  compiler's messages, the app's output and its last frame as a picture.
- Shell builds and [tests](#testing-an-app) every batch of changes and
  installs what passes. Close a running copy and open the app again to see
  it. The model cannot press the app's buttons: try them.
- A request ends after 20 calls of the model, six failed builds or tests in
  a row, or three rounds that bring nothing new. Then, and after **Ctrl+C**,
  Shell puts back the sources of the last installed build and forgets the
  conversation. Closing Shell meanwhile leaves the sources as they are.
- `:clear` does the same by hand. A conversation has room for 256 KiB of
  text and ends with the agent.

## An app's files

An app is a folder in `/apps`. Its name is the app's ID: 1 to 15 lowercase
letters, digits and hyphens.

| Folder | |
| --- | --- |
| `src` | `app.json` and the sources |
| `bin` | What `build` makes: `program`, and `launcher` with the name and the [icon](#app-icons). Shell can copy, move and remove both; without them the icon is muted. |
| `data` | The app's files, which it sees as `/data`. If the folder is missing, the next start creates it. |

## Building and installing

A project needs exactly one of `main.c` for C and `main.ra2` for
[Rabbit2](rabbit2.md) in its `src`. Both start at `main()`. For C, run
`create hello` and `edit /apps/hello/src/main.c` in Shell and type:

```c
#include <stdio.h>

int main(void) {
    char name[64];
    printf("Your name? ");
    if (fgets(name, sizeof name, stdin))
        printf("Hello, %s", name);
    return 0;
}
```

Save with **Ctrl+S**, leave with **Ctrl+Q**, run `build hello` and tap
**hello** in the desktop's app dock. A build that fails leaves the installed
one in place, and a running app keeps its program until it closes.

TinyCC compiles `main.c` and every other `.c` file directly in `src`, where
it also finds headers of your own (`#include "name.h"`). It takes C99 and of
C11 `_Generic`, `_Static_assert`, `_Alignas` and `_Noreturn`, but no
`_Thread_local`, `_Atomic` or `_Complex`, and on arm64 no inline assembler.
An app can call what this chapter lists of [the C library](#the-c-library),
[`<sos2.h>`](#sos2h), [`<sos2/graphics.h>`](#sos2graphicsh),
[`<sos2/terminal.h>`](#sos2terminalh) and [`<sos2/gles.h>`](#sos2glesh), and
nothing else. A Rabbit2 app is `main.ra2`, the files it imports and what is
in `src/assets`.

`create` writes this `src/app.json`:

```json
{
  "name": "hello",
  "icon": "h"
}
```

It has these two fields and no others, in at most 32 KiB. `name` is what the
desktop shows: 1 to 12 printable ASCII characters.

## App icons

`icon` in `src/app.json` is one visible ASCII character, on a tile whose
colour follows from the app's ID, or a drawing:

```json
{
  "name": "Sun",
  "icon": {
    "colors": {"o": "ffd166", "x": "ef476f"},
    "rows": [".oo.", "oxxo", "oxxo", ".oo."]
  }
}
```

`colors` gives printable ASCII characters their colours, `RRGGBB` in six
hexadecimal digits. The dot is transparent and not among them. `rows` is a
square of these characters whose side divides 48: 1, 2, 3, 4, 6, 8, 12, 16,
24 or 48. Shell scales it to 48 × 48 pixels when it builds the app.

## How an app runs

- An app runs once: its icon starts it or returns to it. It goes on behind
  the desktop, where a surface event with no rows in view tells it that it
  is out of sight, and ends when `main` returns, at a fault or with
  **CLOSE**. Nothing is saved for it. Standby freezes it.
- `main` gets no arguments (`argc` is 1). The environment has `HOME=/data`,
  `TMPDIR=/tmp` and `LANG=C`, and the working directory is `/`. `/data`
  keeps the app's files; `/tmp` is in RAM and empty at each start.
- Standard input and output are a [terminal](#sos2terminalh) on the app's
  surface, which their first use starts; an app that draws leaves them
  alone. A newline, `fflush(stdout)` or a wait for input shows what was
  printed. Input comes a line at a time: **Enter** sends it, **Ctrl+D**
  sends what is there or, on an empty line, ends the input, and **Ctrl+C**
  ends the read with `EINTR`. An app that has printed since its last input
  waits for a key before it closes.
- An app that draws has one loop: wait for events, draw what they change,
  present it. It then uses no CPU while nothing happens. Network and sound
  calls never wait, so the same thread serves them too, with a timeout on
  that wait.
- It has up to 544 MiB of memory on 32-bit systems and 1 GiB on 64-bit ones,
  within the free RAM, and ends when it touches more. It has at most 256
  threads, 64 open files and directories, 8 connections and 8 streams of
  sound.

## A first app

```c
#include <stdlib.h>
#include <sos2.h>
#include <sos2/graphics.h>

int main(void) {
    /* The surface's pixels, over which the desktop's columns and rows, where
     * the app draws and events point, are spread. */
    unsigned width = sos2_surface_width(), height = sos2_surface_height();
    uint32_t *pixels = calloc((size_t)width * height, 4);
    struct framebuffer screen = gfx_surface(pixels, width, height, USER_SURFACE_HEIGHT);
    gfx_rect(&screen, 0, 0, (int)screen.columns, USER_SURFACE_HEIGHT, 0x17232c);
    gfx_text(&screen, 16, 16, "Tap anywhere", 3, 0xf1f5f6);
    sos2_surface_present(pixels, 0, 0, 0); /* the first frame is whole */
    for (;;) {
        struct user_event events[16];
        int count = sos2_event_read(events, 16, USER_THREAD_WAIT_FOREVER);
        for (int i = 0; i < count; ++i) {
            if (events[i].type != USER_EVENT_POINTER || events[i].code != 1) continue;
            (void)sos2_haptic_tap();
            int y = events[i].y;
            gfx_rect(&screen, events[i].x - 4, y - 4, 8, 8, 0x61e0bd);
            /* The surface's rows that the square covers. */
            uint32_t top = gfx_pixel_y(&screen, y < 4 ? 0 : (uint32_t)y - 4);
            uint32_t bottom = gfx_pixel_y(&screen, (uint32_t)y + 4);
            if (bottom > height) bottom = height;
            struct user_surface_rect rows = {0, top, width, bottom - top};
            sos2_surface_present(pixels, 0, &rows, 1);
        }
    }
}
```

## The C library

An app built in Shell can call these functions of Newlib and POSIX:

| Header | Functions |
| --- | --- |
| `<stdio.h>` | `fopen` `freopen` `fclose` `fread` `fwrite` `fseek` `ftell` `fflush` `fgets` `fputs` `fgetc` `fputc` `getc` `putc` `getchar` `putchar` `puts` `ungetc` `feof` `ferror` `clearerr` `perror` `setbuf` `setvbuf` `fileno` `remove` `rename`; `printf` `fprintf` `sprintf` `snprintf` `scanf` `fscanf` `sscanf`, also with a `v` before them |
| `<stdlib.h>` | `malloc` `calloc` `realloc` `posix_memalign` `free` `atoi` `strtol` `strtoul` `strtoll` `strtoull` `strtod` `strtof` `abs` `qsort` `bsearch` `rand` `srand` `realpath` `exit` `atexit` `abort` |
| `<string.h>` | `memcpy` `memmove` `memset` `memcmp` `memchr` `memrchr` `strlen` `strnlen` `strcpy` `strncpy` `strcat` `strncat` `strcmp` `strncmp` `strcasecmp` `strncasecmp` `strchr` `strrchr` `strstr` `strdup` `strndup` `strerror` |
| `<math.h>` | `sqrt` `sin` `cos` `tan` `asin` `acos` `atan2` `pow` `log` `exp` `floor` `ceil` `round` `fabs` `fmod` `hypot`, also with an `f` after them |
| `<ctype.h>` | `isalnum` `isalpha` `isblank` `iscntrl` `isdigit` `isgraph` `islower` `isprint` `ispunct` `isspace` `isupper` `isxdigit` `tolower` `toupper` |
| `<fcntl.h>`, `<unistd.h>` | `open` `fcntl`; `close` `read` `write` `pread` `pwrite` `lseek` `fsync` `ftruncate` `dup` `dup2` `isatty` `access` `unlink` `rmdir` `chdir` `getcwd` `sleep` `usleep` `getpid` `sysconf` `getentropy` |
| `<sys/stat.h>`, `<sys/statvfs.h>`, `<dirent.h>` | `stat` `lstat` `fstat` `mkdir`; `statvfs`; `opendir` `readdir` `closedir` |
| `<sys/mman.h>` | `mmap` `munmap` `mprotect` `madvise` |
| `<time.h>`, `<sys/time.h>` | `time` `clock` `clock_gettime` `clock_getres` `nanosleep` `gmtime` `localtime` `mktime` `strftime` `difftime`; `gettimeofday` |
| `<pthread.h>` | Threads, with stack size and detach state; mutexes, with their type and `timedlock`; condition variables, with their clock; read-write locks; keys; `pthread_once`; `sched_yield` |
| `<inttypes.h>`, `<arpa/inet.h>` | `strtoimax` `strtoumax` `imaxabs` `imaxdiv`; `inet_pton` `htonl` `htons` `ntohl` `ntohs` |

`<assert.h>`, `<errno.h>`, `<limits.h>`, `<stdint.h>`, `<stdbool.h>`,
`<stddef.h>`, `<stdarg.h>` and `<float.h>` are there too. A function that
the table lacks, such as `atan`, `strtok` or `getenv`, does not link.

- **Files**: a path has at most 127 bytes once absolute. There are no links,
  owners or modes. `open` takes `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_APPEND`,
  `O_DIRECTORY` and `O_CLOEXEC`; other flags fail with `ENOTSUP`. A file
  holds up to 2,147,483,647 bytes on a data volume and 32 MiB in RAM.
- **Time** is UTC, without time zones, and counts microseconds. The wall
  clock fails with `ENODEV` until the device has learned the time.
- **Memory**: `malloc` has 48 MiB in all on 32-bit systems and 512 MiB on
  the others, and keeps what was freed for itself. `mmap` maps more, private
  and zeroed, or reads a file into memory; `MAP_ALIGNED(n)` aligns memory to
  2^n bytes. `MAP_SHARED` and `MAP_FIXED` fail. `madvise` with
  `MADV_DONTNEED` gives the RAM back.
- **Threads** have a stack of 512 KiB unless set, 4 MiB at most, and 64
  keys. The app ends when `main` returns, or with its last thread. Threads
  cannot be cancelled.
- `getentropy` gives up to 256 random bytes a call. `sysconf` knows the page
  size, the CPUs, the open files, the threads and the memory.
- There are no processes to start, no signals, pipes or sockets and no
  libraries to load. The network is in [`<sos2.h>`](#connections).

Programs built with the SDK on a computer (`engine/sdk.py`) have all of
Newlib with `libm`, and C++ with exceptions, threads and thread-local
storage. Of POSIX they also have `sync`, `msync`, `mincore`, `times`,
`getrusage`, barriers, semaphores and `poll`, which reports every open
descriptor ready and otherwise only sleeps. `syslog` discards, `getuid` and
its like return 0, and `link`, `readlink` and `dlopen` fail.

## `<sos2.h>`

An app's surface, events, clipboard, sound and network. Each function makes
the [system call](#system-calls) of its name (`sos2_net_open` is
`SYS_NET_OPEN`) and returns 0 or more, or a negative `errno` value such as
`-EAGAIN`; none sets `errno`. The header brings in `user_abi.h`, with the
structures and constants.

The desktop is 480 rows tall and as wide as the screen's shape makes it. An
app has the 432 rows (`USER_SURFACE_HEIGHT`) below the top bar and 640 to
1152 columns, 853 on a 16:9 screen, and events count in these. Its surface
has as many pixels as the screen has there, such as 1920 × 972 on 1080 rows:
a `uint32_t` `0xXXRRGGBB` each, whose top byte is ignored, by rows from the
top.

| Function | |
| --- | --- |
| `unsigned sos2_surface_width(void)`, `unsigned sos2_surface_height(void)` | The surface's size in pixels, which stays the same while the app runs. |
| `int sos2_surface_present(const uint32_t *pixels, const struct user_surface_scroll *scroll, const struct user_surface_rect *rects, unsigned count)` | Show a buffer of the whole surface, or `count` rectangles of it, 12 at most, in the surface's pixels. The first frame is the whole surface. `scroll`, unless it is `NULL`, first moves what is shown ([more](#surface-and-events)). |
| `int sos2_event_read(struct user_event *events, unsigned count, uint32_t timeout_us)` | Take up to `count` waiting events and return how many. With none, wait for one up to `timeout_us` microseconds: 0 is not at all, `USER_THREAD_WAIT_FOREVER` without end. |
| `int sos2_surface_keyboard(int wanted)` | Ask for the touch keyboard (1) or let it go (0). |
| `int sos2_surface_multitouch(int wanted)` | Get touches finger by finger, as `USER_EVENT_TOUCH` instead of pointer events. |
| `int sos2_haptic_tap(void)` | Buzz for a press on one of the app's buttons, within 250 ms of it. `-EAGAIN`: there is none. |
| `int sos2_clipboard_read(char *buffer, size_t size)` | Copy up to `size` bytes of the clipboard's UTF-8 text, without a terminator, and return the length of all of it. `-EBUSY`: it is another program's, and no **Ctrl+V** came in the last 250 ms. |
| `int sos2_clipboard_write(const char *text, size_t length)` | Set the clipboard, to 1 MiB at most; 0 bytes empty it. |
| `uint64_t sos2_clock(int kind)` | Microseconds: `USER_CLOCK_MONOTONIC` since the start of the system, `USER_CLOCK_REALTIME` since 1970, or 0 until the device knows the time. |
| `int sos2_memory_info(struct user_memory_info *info)` | The app's memory in pages: `current_pages`, `peak_pages`, `quota_pages` and `available_pages`. |

### Events

`struct user_event` has `type`, `flags`, `modifiers`, `code`, `x`, `y`,
`delta_x` and `delta_y`.

| `type` | |
| --- | --- |
| `USER_EVENT_POINTER` | A finger or the mouse at `x`, `y`. `code` is 1 for a press, 0 for a move and 2 for a release; `flags` has `USER_EVENT_DOWN` while it is down. With `USER_EVENT_CANCEL` it ended without a release: drop what it began. |
| `USER_EVENT_KEY` | A key of a keyboard or the touch keyboard. `code` is its number on the keyboard, not a character. `flags` has `USER_EVENT_DOWN` for a press, with `USER_EVENT_REPEAT` while it is held, and neither for the release. |
| `USER_EVENT_WHEEL` | `delta_x` and `delta_y` steps of the wheel at `x`, `y`; up is positive. |
| `USER_EVENT_SURFACE` | `x` columns and `y` rows are in view: 432 rows, 218 above the touch keyboard, 0 while the app is not on the screen. It is an app's first event and comes again at every change. |
| `USER_EVENT_FOCUS` | The app has the keyboard (`USER_EVENT_FOCUSED` in `flags`) or lost it. |
| `USER_EVENT_RESET` | Events were lost, or the device was in standby: no key or button is down. |
| `USER_EVENT_TOUCH` | A finger at `x`, `y`, one of those that `code`, 0 to 9, tells apart. `flags` has `USER_EVENT_DOWN` with `USER_EVENT_TOUCH_BEGIN` at its start, `USER_EVENT_DOWN` for a move, nothing for the release, and `USER_EVENT_CANCEL` for an end without one. |

`modifiers` is made of `USER_KEY_SHIFT`, `USER_KEY_CTRL`, `USER_KEY_ALT`,
`USER_KEY_META` and `USER_KEY_CAPS_LOCK`. The key numbers are Linux's, and a
row's keys follow each other: Escape 1, `1` 2, Backspace 14, Tab 15, `Q` 16,
Enter 28, `A` 30, `Z` 44, Space 57, Home 102, Up 103, Left 105, Right 106,
End 107, Down 108. The desktop [keeps some keys](#keyboard-and-clipboard)
for itself.

### Sound

A stream takes signed 16-bit stereo frames, left before right, at 48,000 Hz,
and holds half a second of them. The system mixes the streams.

| Function | |
| --- | --- |
| `int sos2_audio_open(int paused)` | A new stream, held (1) or playing (0). `-EAGAIN`: none is left. |
| `int sos2_audio_write(int stream, const int16_t *frames, unsigned count)` | Queue up to `count` frames and return how many, 0 while the queue is full. |
| `int sos2_audio_pause(int stream, int paused)` | Hold the stream (1) or go on (0). |
| `int sos2_audio_flush(int stream)` | Drop the queued frames. |
| `int sos2_audio_volume(int stream, unsigned volume)` | From 0, silent, to `USER_AUDIO_VOLUME_MAX`, as written; for the queued frames too. |
| `int sos2_audio_status(int stream, struct user_audio_status *status)` | How many frames have `played` and are `queued`, the queue's `capacity`, and the `latency`: `played - latency` frames have been heard. Without a sound device (`USER_AUDIO_DEVICE` in `flags`) they count on in silence. |
| `int sos2_audio_close(int stream)` | End the stream. |

### Connections

TCP to a host by its name or IPv4 address. No call waits: open a connection,
ask for its status every few milliseconds, with that timeout on
`sos2_event_read`, and read and write once it is connected. There are no BSD
sockets, no listening and no TLS.

| Function | |
| --- | --- |
| `int sos2_net_open(const char *host, unsigned port)` | Begin a connection and return its handle. |
| `int sos2_net_status(int handle, struct user_net_status *status)` | `state` is `USER_NET_CONNECTING`, `USER_NET_CONNECTED` or `USER_NET_FAILED`, with the reason in `error`; `readable` and `writable` count bytes. `sos2_net_status(0, NULL)` returns the network's flags: `USER_NET_DEVICE`, `USER_NET_LINK` and, once it can be used, `USER_NET_ADDRESS`. |
| `int sos2_net_read(int handle, void *buffer, size_t size)` | Up to 4,096 bytes; 0 at the end, `-EAGAIN` for nothing yet. |
| `int sos2_net_write(int handle, const void *data, size_t size)` | How many bytes were taken, up to 4,096; `-EAGAIN` for none now. |
| `int sos2_net_close(int handle)` | End the connection. |

## `<sos2/graphics.h>`

Drawing into a buffer, which `sos2_surface_present` then shows. Colours are
`0xRRGGBB`. Anything else an app draws itself, into the buffer's memory.

| Function | |
| --- | --- |
| `struct framebuffer gfx_surface(uint32_t *pixels, uint32_t width, uint32_t height, uint32_t rows)` | What the others draw on: a buffer of `width` × `height` pixels. With `USER_SURFACE_HEIGHT` for `rows` they draw in the desktop's columns and rows, as events count, at the surface's own resolution; its field `columns` says how many. With 0 they draw in the buffer's pixels. |
| `void gfx_rect(struct framebuffer *fb, int x, int y, int w, int h, uint32_t color)` | A filled rectangle, cut to the buffer. |
| `void gfx_text(struct framebuffer *fb, int x, int y, const char *text, unsigned scale, uint32_t color)` | Printable ASCII in DejaVu Sans Mono, `?` for the rest. Characters are 6 × `scale` apart, capitals 7 × `scale` tall from `y` down, lines (`\n`) 8 × `scale` apart. A glyph reaches up to `scale` above `y` and left of `x`, and to 10 × `scale` below `y`. |
| `int gfx_text_width(const char *text, unsigned scale)` | The width of its widest line. |
| `void gfx_text_within(struct framebuffer *fb, int x, int y, const char *text, unsigned scale, uint32_t color, unsigned width)` | One line, cut to the characters that fit. |
| `void gfx_image(struct framebuffer *fb, int x, int y, int width, int height, const uint32_t *pixels)` | An image of `0xAARRGGBB` pixels, without those whose alpha is below 128. |
| `uint32_t gfx_pixel_x(const struct framebuffer *fb, uint32_t x)`, `uint32_t gfx_pixel_y(const struct framebuffer *fb, uint32_t y)` | The buffer's pixel where a column or row begins, for the rectangles to present. |
| `void gfx_glyph(struct framebuffer *fb, int x, int y, int width, int height, char c, uint32_t color)` | One character in a box of the buffer's pixels, as tall as a line of the face. |
| `int gfx_glyph_width(int height)` | How wide such a box is for characters side by side. |

A `scale` that covers fewer than 1.5 of the buffer's pixels or more than 21
draws a 5 × 7 bitmap font, as does a box less than 18 or more than 254
pixels tall.

## `<sos2/terminal.h>`

A terminal on the surface: 24 rows of cells, about 90 columns on a 16:9
screen, 16 colours, the keyboard and the pointer. Standard input and output
use it, as do Rabbit2 and Shell. Over Telnet it has 80 columns, and no
pointer.

| Group | Functions |
| --- | --- |
| Start | `term_start()` clears the screen. Call it before the others, unless standard input or output came first. |
| Keys | `term_getchar()` waits for a key, `term_keyboard()` returns -1 without one: ASCII from a US keyboard, 1 to 26 for **Ctrl** with a letter, or `TERM_KEY_*`, such as `TERM_KEY_UP`. They bring up the touch keyboard, unless `term_touch_keyboard(0)` said not to. A paste types its first line. |
| Pointer | `term_mouse(&x, &y)` returns 1 while a finger or the mouse's button is down, and where in the desktop's pixels. |
| Gestures | After `term_gestures(1)` the keys include `TERM_KEY_TAP`, with the cell from `term_tap(&col, &row)`, `TERM_KEY_SCROLL_UP` and `TERM_KEY_SCROLL_DOWN` for each row of a drag or the wheel, `TERM_KEY_RESIZE` when other rows are in view, and `TERM_KEY_PASTE`, for the app to read the clipboard. |
| Text | `term_size(&cols, &rows)`, `term_visible_rows()` (those above the touch keyboard), `term_color(fg, bg)` with `TERM_COLOR_*`, `term_cursor(col, row)` (negative hides it), `term_clear(row)` (negative clears all), `term_putchar(c)`, `term_putchar_at(c, col, row)`, `term_print(text)`, `term_print_at(text, col, row)`. `term_prompt(text)` begins a line and prints it in white. |
| Pixels | `term_display(&width, &height)` and `term_fill(x, y, w, h, rgb)` draw under the cells, in the desktop's pixels. |
| Long work | Between `term_run(1)` and `term_run(0)`, **Ctrl+C** sets `term_stop` instead of being a key. Call `term_poll()` now and then: it shows what was printed and reads the input. |

## `<sos2/gles.h>`

OpenGL ES and EGL 1.5, from the system's [Mesa](gpu.md#the-gl-library). The
phones' Adrenos have OpenGL ES 3.0, PCs with Intel Gen9 graphics 3.2, and
all others 3.1 from softpipe, on the CPU. `glGetString(GL_RENDERER)` tells
which. All functions of EGL 1.5 and OpenGL ES 3.2 link; `eglGetProcAddress`
finds the extensions'. A program built with the SDK on a computer links
`-lgles`.

There are no windows. An app draws into a framebuffer object and shows what
it reads back from it:

1. Call `eglGetDisplay(EGL_DEFAULT_DISPLAY)` and `eglInitialize`.
2. Call `eglChooseConfig` with `EGL_SURFACE_TYPE` `EGL_PBUFFER_BIT` (its
   default asks for windows) and `EGL_RENDERABLE_TYPE` `EGL_OPENGL_ES3_BIT`,
   `eglCreateContext` with `EGL_CONTEXT_CLIENT_VERSION` 3, and
   `eglMakeCurrent` with `EGL_NO_SURFACE` for both surfaces.
3. Bind a framebuffer object with a `GL_RGBA8` renderbuffer of the surface's
   size, set `glViewport(0, 0, width, height)` and draw.
4. `int sos2_gles_read(uint32_t *pixels, unsigned width, unsigned height)`
   copies the bound framebuffer into the app's buffer, the top row first.
   Show it with `sos2_surface_present(pixels, NULL, NULL, 0)`. `-EIO`: a GL
   error.

A context with a framebuffer of 256 × 256 takes 6 to 11 MiB. Each thread
makes a context of its own current. [GPU](gpu.md#webgl) says what softpipe
and the Adrenos manage.

## `<sos2/system.h>`

What the engine, Update, Shell and libraries such as Mesa and SQLite use
beneath the C library, by the rules of `<sos2.h>`.

| Function | |
| --- | --- |
| `const struct user_start *sos2_start(void)` | The [start block](#a-process) |
| `int sos2_thread_wait(uint32_t *word, uint32_t expected, uint32_t timeout_us)`, `int sos2_thread_wake(uint32_t *word, unsigned count)` | [`SYS_THREAD_WAIT` and `SYS_THREAD_WAKE`](#threads), a futex |
| `int sos2_thread_suspend(pthread_t thread, struct user_thread_context *context)`, `int sos2_thread_resume(pthread_t thread)` | [`SYS_THREAD_CONTROL`](#threads) |
| `int sos2_path_lock(const char *path, int locked)` | [`SYS_PATH_LOCK`](#files) |
| `int sos2_path_absolute(const char *path, char out[USER_PATH_MAX + 1])` | A path made absolute and canonical, as the C library does before each call |
| `void sos2_memory_sync(const void *code, size_t size)` | Lets every CPU run code just written in the JIT window; not on x86, which has none |
| `sos2_gpu`, `sos2_browser_state`, `sos2_browser_open`, `sos2_browser_notice`, `sos2_app_run`, `sos2_update`, `sos2_terminal_read`, `sos2_terminal_write` | The system calls of these names, for the programs that may make them |
| `int sos2_device_register(const struct sos2_device *device)` | Lets a library answer `open`, `ioctl` and `mmap` for one device path within the process, as Mesa's does for `/dev/dri/renderD128` |

# System calls

`sdk/include/user_abi.h` defines the interface, with every constant,
structure and limit. This part says what the calls do.

## Conventions

A call takes its number and up to four arguments in registers and returns
one result (`call4` in `sdk/runtime/syscall.h`).

| System | Instruction | Number | Arguments | Result | Also changed |
| --- | --- | --- | --- | --- | --- |
| arm32 | `svc #0` | r7 | r0-r3 | r0 | |
| arm64 | `svc #0` | x8 | x0-x3 | x0 | |
| x64 | `syscall` | rax | rdi, rsi, rdx, r10 | rdi | rcx, r11 |
| x86 | `int $0x80` | eax | ebx, ecx, edx, esi | ebx | |

- A result from -4095 to -1 is an error: a value of the C library's `errno`,
  negated, the same on every system. The kernel calls them `USER_ENOENT` and
  so on. All else is a value or an address. On x86 an address can read as
  negative, so test `(unsigned)result >= (unsigned)-4095`.
- A number above 47 gives `USER_ENOSYS`, and so does a call that the program
  may not make: each section says who may.
- A bad pointer gives `USER_EFAULT`. Paths and host names go as an address
  and a length, without a terminator.
- A call that waits, for a file, a device or the desktop, holds up only its
  thread.
- Names keep to a scheme: `SYS_<OBJECT>_<VERB>`, or `SYS_<OBJECT>` with an
  operation as its first argument; OPEN, CLOSE, READ and WRITE for what
  streams, INFO for what a thing is, STATUS for the state of a stream;
  `USER_<OBJECT>_<NAME>` for a constant, with `_MAX` for a limit;
  `struct user_<object>_<noun>`.

## A process

Each page, app, Shell and Update is a process: a static ELF program, linked
at fixed addresses.

| | arm32 | x86 | arm64, x64 |
| --- | --- | --- | --- |
| User memory | `0x10000000`-`0x40000000` | `0x80000000`-`0xc0000000` | `0x1000000000`-`0x1100000000` |
| GL library, from `USER_LIBRARY_BASE` | `0x10000000` | `0x80000000` | `0x1000000000` |
| Program, from `USER_IMAGE_BASE` | `0x11000000` | `0x81000000` | `0x1010000000` |
| Heap, `USER_HEAP_BASE`-`USER_HEAP_END` | `0x15000000`-`0x3f000000` | `0x8c000000`-`0xbf000000` | `0x1040000000`-`0x10e0000000` |
| First thread's stack | 2 MiB | 2 MiB | 4 MiB |
| Memory, `USER_MEMORY_QUOTA` | 544 MiB | 544 MiB | 1 GiB |
| Stack alignment, `USER_STACK_ALIGN` | 8 | 16 | 16 |

- The first thread starts at the ELF entry, with the address of the start
  block, `struct user_start`, as its first argument. It holds the stack, the
  process's id, the surface's size, the CPUs for its threads and a web
  page's address and engine options. None of it changes while the process
  runs, so no call asks for it.
- `surface` in it is the kernel's copy of the surface, read-only, for a
  program to compare its next frame with. The copy begins at the row that
  `SYS_SURFACE_PRESENT` returned and wraps: row `y` is its row
  `(start + y) % surface_height`.
- `library` in it is the header of the system's GL library, `/lib/gles`,
  which pages, apps and tests have in their memory. A program that links
  [`libgles`](#sos2glesh) starts it. For its thread-local data every program
  leaves `USER_TLS_LIBRARY` (256) bytes next to the thread pointer, from 16
  bytes past it on ARM, just below it on x64 and x86. The SDK's runtime
  does.
- Pages are 4 KiB. A mapping takes RAM, zeroed, when it is first touched.
  Touching memory beyond the quota or the free RAM ends the process, as a
  fault does. What it had open goes with it.
- `USER_ABI_VERSION` is the ELF machine in the high 16 bits and the
  interface's revision in the low 16. The kernel starts an app only if both
  are its own.

## Process and time

For every program.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 0 | `SYS_PROCESS_EXIT` | signed 32-bit status | does not return |
| 1 | `SYS_CLOCK_READ` | clock, `uint64_t *` | 0 |
| 2 | `SYS_RANDOM_READ` | buffer, size | bytes written |

- **`SYS_PROCESS_EXIT`** ends all threads. Only a [test](#testing-an-app)
  reports the status.
- **`SYS_CLOCK_READ`** stores microseconds: `USER_CLOCK_MONOTONIC` (0) since
  the start of the system, `USER_CLOCK_REALTIME` (1) since 1970 in UTC,
  `USER_ENODEV` until it is known, and the CPU time of the process,
  `USER_CLOCK_PROCESS` (2), and of the thread, `USER_CLOCK_THREAD` (3). A
  program reads the monotonic clock without a call, from the CPU's counter
  through `user_timer_us`: the generic timer's virtual count on ARM, on x64
  and x86 the TSC shifted right by `USER_COUNTER_SHIFT`, whose frequency is
  in the start block.
- **`SYS_RANDOM_READ`** gives 256 bytes at most, or fewer. `USER_EAGAIN`:
  call again. `USER_ENODEV`: the device has no working source.

## Threads

A process has up to 256 (`USER_THREAD_MAX`), the first with id 1. Shell and
Update have only that one. `SYS_THREAD_CONTROL` is for pages.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 3 | `SYS_THREAD_CREATE` | `struct user_thread_start *` | the new thread's id |
| 4 | `SYS_THREAD_EXIT` | | does not return |
| 5 | `SYS_THREAD_TLS` | thread pointer, completion word or 0 | 0 |
| 6 | `SYS_THREAD_WAIT` | word or 0, expected, timeout in µs | 0 |
| 7 | `SYS_THREAD_WAKE` | word, count | threads woken |
| 8 | `SYS_THREAD_CONTROL` | id, `USER_THREAD_SUSPEND`/`RESUME`, context or 0 | 0 |

- **`SYS_THREAD_CREATE`** takes `entry`; `argument`, for the first argument
  register; `stack`, the lowest address of 4 KiB to 4 MiB that the caller
  mapped, and their `size`, both aligned to `USER_STACK_ALIGN`; `tls`, the
  thread pointer; and `completion`, a word's address or 0. The word holds
  the id before the thread runs, and 0 once it has ended, when its waiters
  wake: that is how to join a thread. `USER_EAGAIN`: no thread is left.
- **`SYS_THREAD_EXIT`** ends the thread, and with the last one the process.
- **`SYS_THREAD_TLS`** sets the caller's thread pointer (TPIDRURO on arm32,
  TPIDR_EL0 on arm64, the FS base on x64, the GS base on x86) and, if given,
  its completion word.
- **`SYS_THREAD_WAIT`** on an aligned 32-bit word is a futex: the thread
  sleeps while the word holds `expected`. It returns 0 when woken,
  `USER_EAGAIN` if the word differed and `USER_ETIMEDOUT` after the timeout,
  unless that is `USER_THREAD_WAIT_FOREVER`. With word and `expected` 0 it
  sleeps, up to 1,000,000 µs; 0 µs gives up the rest of the thread's 5 ms on
  the CPU.
- **`SYS_THREAD_CONTROL`** stops another thread until it is resumed as
  often, 16 times at most (`USER_EAGAIN`), and stores its registers in the
  context, for a garbage collector to scan. The caller itself is
  `USER_EDEADLK`.

## Memory

For every program. Sizes are in pages. Permissions are `USER_MEMORY_READ`
(1), `USER_MEMORY_WRITE` (2) and `USER_MEMORY_EXEC` (4): none, or with read.
Only the JIT window of web pages is writable and executable together: x86
has none.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 9 | `SYS_MEMORY_MAP` | lower, upper, pages, flags | the address |
| 10 | `SYS_MEMORY_PROTECT` | address, pages, permissions | 0 |
| 11 | `SYS_MEMORY_UNMAP` | address, pages | 0 |
| 12 | `SYS_MEMORY_DISCARD` | address, pages | 0 |
| 13 | `SYS_MEMORY_INFO` | `struct user_memory_info *` | 0 |
| 48 | `SYS_MEMORY_SYNC` | address, bytes | 0 |

- **`SYS_MEMORY_MAP`** maps zeroed memory at the lowest fit in [lower,
  upper) of the heap, or exactly there if that is its size and it is free.
  The flags are the permissions and, from bit 8, log2 of an alignment in
  pages, 18 at most. `USER_ENOMEM`: no room.
- **`SYS_MEMORY_PROTECT`**, **`SYS_MEMORY_UNMAP`** and
  **`SYS_MEMORY_DISCARD`** take mapped pages of the heap only, and stop the
  process's other threads for a moment. Discarding gives the RAM back; the
  pages then read as zero.
- **`SYS_MEMORY_INFO`** counts the pages in use now and at most, the quota,
  and what is available of it and of the free RAM.
- **`SYS_MEMORY_SYNC`** is for pages: every CPU then runs the code written
  at these bytes of the JIT window. ARM32 needs the call, as its programs
  cannot maintain caches; `sos2_memory_sync` does the same without it on
  arm64, and x64 needs nothing.

## Files

For every program, each with a view of its own.

| Path | |
| --- | --- |
| `/certs`, `/fonts`, `/audio`, `/lib/tcc` | The system's, read-only. Update sees `/certs`, all others `/fonts` too, pages also `/audio` and Shell `/lib/tcc`. |
| `/data` | The program's own persistent files: `/data/browser` for pages, `/apps/<id>/data` for an app, RAM for a test. Shell sees all but the kernel's `/data/settings`, Update has none. |
| `/apps` | The projects, for Shell. |
| `/tmp` | The process's own, in RAM: up to 128 files and folders, gone with it. Update has none. |
| `/session` | What the open pages share, in RAM. |

A path is absolute, without `.`, `..`, empty parts or a `/` at the end
(`USER_EINVAL`), and has 1 to 127 bytes (`USER_ENAMETOOLONG`). A process has
64 handles for files and directories, from 1 on. A file holds up to
2,147,483,647 bytes on a data volume and 32 MiB in RAM, where `/session` and
every `/tmp` share 24 MiB.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 14 | `SYS_FILE_OPEN` | path, length, flags | a handle |
| 15 | `SYS_FILE_CLOSE` | handle | 0 |
| 16 | `SYS_FILE_READ` | handle, buffer, size, offset | bytes read, 0 at the end |
| 17 | `SYS_FILE_WRITE` | handle, data, size, offset | bytes written |
| 18 | `SYS_FILE_SIZE` | handle | the size |
| 19 | `SYS_FILE_TRUNCATE` | handle, size | 0 |
| 20 | `SYS_FILE_SYNC` | handle | 0 |
| 21 | `SYS_FILE_NEXT` | handle, `struct user_file_entry *` | 1, or 0 at the end |
| 22 | `SYS_PATH_INFO` | path, length, `struct user_path_info *` | 0 |
| 23 | `SYS_PATH_MKDIR` | path, length | 0 |
| 24 | `SYS_PATH_REMOVE` | path, length | 0 |
| 25 | `SYS_PATH_RENAME` | path, length, new path, its length | 0 |
| 26 | `SYS_PATH_LOCK` | path, length, 1 or 0 | 0 |
| 27 | `SYS_VOLUME_INFO` | path, length, `struct user_volume_info *` | 0 |

- **`SYS_FILE_OPEN`** flags: `USER_FILE_READ` (1, also what 0 means);
  `USER_FILE_WRITE` (2) and with it `USER_FILE_CREATE` (4),
  `USER_FILE_EXCLUSIVE` (8: `USER_EEXIST` if it is there) and
  `USER_FILE_TRUNCATE` (16); `USER_FILE_DIRECTORY` (32) for `SYS_FILE_NEXT`.
  `USER_EMFILE`: no handle is left.
- **`SYS_FILE_READ`** and **`SYS_FILE_WRITE`** move up to 65,536 bytes (more
  is `USER_EINVAL`) at the offset given, a write also beyond the end or,
  with `USER_FILE_END`, at it.
- **`SYS_FILE_SYNC`** makes what was written durable, as closing does.
- **`SYS_PATH_REMOVE`** removes a file or an empty directory.
  **`SYS_PATH_RENAME`** moves one within its volume (`USER_EXDEV`), in place
  of a file or an empty directory. In RAM a file that is gone so stays
  readable through its open handles; on a data volume they give `USER_EIO`.
- **`SYS_PATH_LOCK`**, for pages, takes (1) or releases (0) a lock on a
  path. `USER_EBUSY`: another process holds it. `USER_EAGAIN`: the process
  holds four already. Releasing it commits the holder's writes and taking it
  shows them, so that pages can share a database.

## Network

For every program but a test: TCP connections out, eight a process, fewer
while many programs use the network. Every call returns at once.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 28 | `SYS_NET_OPEN` | host, length, port | a handle |
| 29 | `SYS_NET_CLOSE` | handle | 0 |
| 30 | `SYS_NET_READ` | handle, buffer, size | bytes read, 0 at the end |
| 31 | `SYS_NET_WRITE` | handle, data, size | bytes taken |
| 32 | `SYS_NET_STATUS` | handle or 0, `struct user_net_status *` or 0 | 0 or flags |

- **`SYS_NET_OPEN`** looks up the name, of up to 253 letters, digits,
  hyphens and dots, and connects within 15 s. `USER_ENETDOWN`: no network.
  `USER_EAGAIN`: the process's share is in use, so try later. `USER_EMFILE`:
  it has all eight.
- **`SYS_NET_READ`** and **`SYS_NET_WRITE`** move at most 4,096 bytes; a
  larger size is `USER_EINVAL`. `USER_EAGAIN`: not connected yet, nothing to
  read or no room to write. What has arrived comes before the end or the
  failure's error.
- **`SYS_NET_STATUS`** is as [`sos2_net_status`](#connections). TLS is the
  program's own, with the certificates in `/certs`.

## Surface and events

For all but the Telnet Shell, whose screen is a terminal; a test's surface
is not shown. Pixels and events are as in [`<sos2.h>`](#sos2h).

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 33 | `SYS_SURFACE_PRESENT` | `struct user_surface_frame *` | the start row |
| 34 | `SYS_SURFACE_CONTROL` | `USER_SURFACE_*`, value | 0 |
| 35 | `SYS_EVENT_READ` | `struct user_event *`, count, timeout in µs | events stored |
| 36 | `SYS_CLIPBOARD` | `USER_CLIPBOARD_READ`/`WRITE`, buffer, length | the text's length, or 0 |
| 42 | `SYS_TERMINAL_READ` | buffer, size, timeout in µs | bytes read |
| 43 | `SYS_TERMINAL_WRITE` | data, size | bytes taken |

- **`SYS_SURFACE_PRESENT`** checks the whole frame, then changes the
  kernel's copy of the surface: first the scroll, which moves the pixels of
  `scroll.rect` by `dx`, `dy`, each less than the rectangle, then up to 12
  rectangles inside the surface from `pixels`, a buffer of all of it. With
  neither it takes the whole buffer, as a first frame must be.
  `USER_EAGAIN`: the display still draws the frame before;
  `sos2_surface_present` tries again by itself.
- A scroll of the whole surface by rows moves the copy's start row instead
  of its pixels. The rows it uncovers hold those that went out on the other
  side, for the rectangles to cover.
- **`SYS_SURFACE_CONTROL`** takes `USER_SURFACE_KEYBOARD` (0),
  `USER_SURFACE_MULTITOUCH` (1, for apps) and `USER_SURFACE_HAPTIC` (2), as
  `sos2_surface_keyboard`, `sos2_surface_multitouch` and `sos2_haptic_tap`
  do.
- **`SYS_EVENT_READ`** takes from a queue of 128 events, in which moves in a
  row replace each other. Only the program on the screen gets input.
- **`SYS_CLIPBOARD`** holds one text for all programs. Only the one on the
  screen may use it, and neither Update nor a test.
- **`SYS_TERMINAL_READ`** and **`SYS_TERMINAL_WRITE`** are the connection of
  the [Telnet Shell](architecture.md#telnet), which `USER_START_TERMINAL` in
  the start block's `flags` tells it is, and the input and output of a test
  (`USER_START_TESTING`). They wait as `SYS_EVENT_READ` does. A terminal may
  take less than it is given, a test's output takes all.

## Audio

For pages and apps: streams of signed 16-bit stereo at 48,000 Hz, eight a
process and 32 in all, which the kernel mixes. A web page has one for each
media element and audio context with sound.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 37 | `SYS_AUDIO_OPEN` | 1 (held) or 0 | the stream |
| 38 | `SYS_AUDIO_CLOSE` | stream | 0 |
| 39 | `SYS_AUDIO_WRITE` | stream, frames, their count | frames taken |
| 40 | `SYS_AUDIO_CONTROL` | stream, `USER_AUDIO_PAUSE`/`FLUSH`/`VOLUME`, value | 0 |
| 41 | `SYS_AUDIO_STATUS` | stream or 0, `struct user_audio_status *` | 0 |

They do what [`<sos2.h>`](#sound)'s functions of these names do. A stream
that is not the process's gives `USER_EBADF`. The status of stream 0 is the
device's: `latency`, `flags` and `display_us`, about how long a frame of the
program on the screen takes to show.

## GPU

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 44 | `SYS_GPU` | operation, address or handle | by operation |

For pages and apps, through Mesa in the GL library: programs use
[`<sos2/gles.h>`](#sos2glesh). `USER_GPU_INFO` (0) returns the driver: 0 for
none, `USER_GPU_ADRENO` (1) on the phones, `USER_GPU_INTEL` (2) on PCs with
Intel Gen9 graphics. The other operations are for buffers, jobs and, on
Intel, contexts: see `sdk/include/user_abi.h` and [GPU](gpu.md). Without a
GPU they give `USER_ENODEV`.

## System programs

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 45 | `SYS_BROWSER` | `USER_BROWSER_*`, address, length | 0 |
| 46 | `SYS_APP_RUN` | `USER_RUN_*`, request or result, screen, its size | by operation |
| 47 | `SYS_UPDATE` | `USER_UPDATE_*`, address, size | by operation |

- **`SYS_BROWSER`** is for pages: `USER_BROWSER_STATE` gives the desktop the
  page's address and title, `USER_BROWSER_OPEN` opens an address in a new
  page, if this one is on the screen (`USER_EBUSY`), and
  `USER_BROWSER_NOTICE` shows a line in green in the top bar.
- **`SYS_APP_RUN`** is for Shell and its [tests](#testing-an-app), one at a
  time. `USER_RUN_START` takes a `struct user_run_request`: the project's
  ID, the file staged in its `bin`, its SHA-256 and the input.
  `USER_RUN_POLL` returns 0 until the test has ended, then once 1, with a
  `struct user_run_result` and, if asked, the last frame, `layout_width` ×
  432 RGB pixels. `USER_RUN_CANCEL` stops it, as closing Shell does.
- **`SYS_UPDATE`** installs and tries system updates and restarts the
  device, for Update and Shell, each with operations of its own.
