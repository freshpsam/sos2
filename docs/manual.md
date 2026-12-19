# Programmer's manual

The system calls of the SOS2 kernel, and the interface native apps are
written against. Part 1 is the kernel's side, as `include/user_abi.h`
defines it. Part 2 is the SDK's side (`sdk/`), which is what an app
normally uses. The header stays the reference for structure layouts;
[Architecture](architecture.md) tells how the kernel works behind them.

- [Part 1: system calls](#part-1-system-calls)
  - [Calling convention](#calling-convention) · [Names](#names) ·
    [Errors](#errors) · [A process](#a-process)
  - [Process and time](#process-and-time) · [Threads](#threads) ·
    [Memory](#memory) · [Files](#files) · [Network](#network) ·
    [Surface and events](#surface-and-events) · [Audio](#audio) · [GPU](#gpu) ·
    [System programs](#system-programs)
- [Part 2: writing an app](#part-2-writing-an-app)
  - [Shell](#shell) · [Testing an app](#testing-an-app) · [Coding agent](#coding-agent) · [An app's files](#an-apps-files) ·
    [Building and installing](#building-and-installing) · [App icons](#app-icons) ·
    [How an app runs](#how-an-app-runs) · [A first app](#a-first-app)
  - [`<sos2.h>`](#sos2h) · [`<sos2/graphics.h>`](#sos2graphicsh) ·
    [`<sos2/terminal.h>`](#sos2terminalh) · [`<sos2/gles.h>`](#sos2glesh) ·
    [`<sos2/system.h>`](#sos2systemh) · [The C library](#the-c-library) ·
    [Limits](#limits)

# Part 1: system calls

## Calling convention

A call takes its number and up to four arguments in registers and returns
one result. Arguments and results are register-wide (32 bits on ARM32 and
x86, 64 on arm64 and x64). `sdk/runtime/syscall.h` has the inline `call4`.

| System | Instruction | Number | Arguments | Result | Also changed |
| --- | --- | --- | --- | --- | --- |
| ARM32 | `svc #0` | r7 | r0-r3 | r0 | |
| arm64 | `svc #0` | x8 | x0-x3 | x0 | |
| x64 | `syscall` | rax | rdi, rsi, rdx, r10 | rdi | rcx, r11 |
| x86 | `int $0x80` | eax | ebx, ecx, edx, esi | ebx | |

- A result from -4095 to -1 is an error (below); anything else is a value
  or an address. An address may read as negative on x86, so a result that
  may be one is tested as `(unsigned)result >= (unsigned)-4095`.
- There are 60 calls, numbered 0 to 59 without gaps. Any other number
  returns `USER_ENOSYS`.
- The kernel checks every pointer: a bad one returns `USER_EFAULT`, never a
  fault. A structure's size is never passed beside it: `USER_ABI_VERSION`
  names the layouts.
- The calling thread's CPU handles sleeps, waits, wakes, clock reads and
  thread-pointer changes, plus `SYS_MEMORY_MAP`, `SYS_MEMORY_CHECK` and
  `SYS_MEMORY_INFO`. CPU 0 handles the other calls. File, network and device
  calls block only their caller. Before unmapping, protecting or discarding
  memory, or suspending a thread, CPU 0 waits for the process's other
  threads to leave user mode.

## Names

One scheme names everything that crosses to the kernel:

- A call is `SYS_<OBJECT>_<VERB>`, or `SYS_<OBJECT>_<NOUN>` where it only
  reads or sets that noun. The objects are PROCESS, CLOCK, RANDOM, THREAD,
  MEMORY, FILE (a handle), PATH (a name), VOLUME, NET, SURFACE, EVENT, TERMINAL,
  HAPTIC, CLIPBOARD, GAMEPAD, AUDIO, GPU, UPDATE and BROWSER. `SYS_GPU`,
  which Mesa alone calls, and `SYS_UPDATE`, which Update and Shell alone
  call, take their verb as a first argument, an operation.
- What streams is opened, closed, read and written: OPEN, CLOSE, READ and
  WRITE mean the same for files, connections, events, terminals and sound.
- INFO describes a thing; STATUS is the state of a stream the process
  opened.
- A constant is `USER_<OBJECT>_<NAME>`, a structure
  `struct user_<object>_<noun>`, and a limit ends in `_MAX`.
- A path or a host name is an address and a length, without a terminator.

## Errors

Errors are the C library's `errno` values, negated; they are the same on
all four systems, so `errno = -result`.

| Name | Value | | Name | Value |
| --- | --- | --- | --- | --- |
| `USER_ENOENT` | -2 | | `USER_EMFILE` | -24 |
| `USER_ESRCH` | -3 | | `USER_EFBIG` | -27 |
| `USER_EIO` | -5 | | `USER_ENOSPC` | -28 |
| `USER_EBADF` | -9 | | `USER_EROFS` | -30 |
| `USER_EAGAIN` | -11 | | `USER_EDEADLK` | -45 |
| `USER_ENOMEM` | -12 | | `USER_ENOSYS` | -88 |
| `USER_EFAULT` | -14 | | `USER_ENOTEMPTY` | -90 |
| `USER_EBUSY` | -16 | | `USER_ENAMETOOLONG` | -91 |
| `USER_EEXIST` | -17 | | `USER_ECONNRESET` | -104 |
| `USER_EXDEV` | -18 | | `USER_ECONNREFUSED` | -111 |
| `USER_ENODEV` | -19 | | `USER_ECONNABORTED` | -113 |
| `USER_ENOTDIR` | -20 | | `USER_ENETUNREACH` | -114 |
| `USER_EISDIR` | -21 | | `USER_ENETDOWN` | -115 |
| `USER_EINVAL` | -22 | | `USER_ETIMEDOUT` | -116 |
| | | | `USER_EHOSTUNREACH` | -118 |

A program compares a result with `-EAGAIN` and the like from `<errno.h>`;
the `USER_E*` names are the kernel's spelling of the same numbers.

## A process

A program is a static ELF executable, linked at fixed addresses inside the
user window. Each open web page and each running app is one process.

| | ARM32 | x86 | arm64, x64 |
| --- | --- | --- | --- |
| User window | `0x10000000`-`0x40000000` | `0x80000000`-`0xc0000000` | `0x1000000000`-`0x1100000000` |
| GL library (`USER_LIBRARY_BASE`-`USER_LIBRARY_END`) | `0x10000000`-`0x11000000` | `0x80000000`-`0x81000000` | `0x1000000000`-`0x1010000000` |
| Program (`USER_IMAGE_BASE`-`USER_IMAGE_END`) | `0x11000000`-`0x18000000` | `0x81000000`-`0x8c000000` | `0x1010000000`-`0x1020000000` |
| Heap (`USER_HEAP_BASE`-`USER_HEAP_END`) | `0x18000000`-`0x3f000000` | `0x8c000000`-`0xbf000000` | `0x1040000000`-`0x10e0000000` |
| First thread's stack | 2 MiB | 2 MiB | 4 MiB |
| Memory quota (`USER_MEMORY_QUOTA`) | 544 MiB | 544 MiB | 1 GiB |
| Stack alignment (`USER_STACK_ALIGN`) | 8 | 16 | 16 |

The first thread starts at the ELF entry with its first argument register
pointing to the start block, which lies on its stack:

```c
struct user_start {
    user_ptr stack, stack_size;  /* the first thread's */
    user_ptr options;            /* a web page's engine options, or 0 */
    uint32_t process;            /* the process id */
    uint32_t cpus;               /* CPUs that run threads */
    uint32_t surface_width, surface_height;
    uint32_t counter_frequency;  /* x64 and x86: the time counter's; 0 on ARM */
    user_ptr library;            /* the GL library's header, or 0 */
    user_ptr surface;            /* the presented surface, read-only, or 0 */
};
```

- None of it changes while the process runs, so there is no call for the
  process id, the CPU count or the surface's size. `cpus` is 1 with one
  CPU, else one fewer than the CPUs running, since CPU 0 keeps to the
  kernel's services. `counter_frequency` is that of the TSC shifted right
  by `USER_COUNTER_SHIFT`.
- `surface` is the kernel's copy of the surface as the process last
  presented it, mapped read-only at `USER_SURFACE_BASE`: a program can
  compare its next frame with it and present only what differs. Its rows
  begin at the start row that `SYS_SURFACE_PRESENT` returns and wrap:
  surface row `y` is its row `(start + y) % surface_height`.
- Every process also maps the system's GL library, `/lib/gles`, at
  `USER_LIBRARY_BASE`, and `library` points to its header there; a program
  that links [`libgles`](#sos2glesh) starts it, others never run it. Its
  code is shared with every other process; its data is the process's own.
- A program's thread-local storage, aligned to `USER_TLS_ALIGN` (16),
  leaves the library `USER_TLS_LIBRARY` (256) bytes next to the thread
  pointer: from 16 bytes past it on ARM, after the TCB, and just below it on
  x64 and x86. The SDK's runtime and linker scripts see to it.
- Pages are 4 KiB. A mapping takes RAM only when first touched, zeroed.
  Touching memory with the quota or free RAM spent stops the process, as a
  fault does. Writable memory is never executable in an app.
- A fault ends the process and nothing else. So does **Close** on the top
  bar. All of the process's files, connections, audio and memory go with it.
- `USER_ABI_VERSION` holds the ELF machine number in the high 16 bits and
  the interface revision (5) in the low 16 bits. The kernel starts an
  installed app only when both match.

## Process and time

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 0 | `SYS_PROCESS_EXIT` | signed 32-bit status | does not return |
| 1 | `SYS_CLOCK_READ` | clock, `uint64_t *` | 0 |
| 2 | `SYS_RANDOM_READ` | buffer, size | bytes written |

- **`SYS_PROCESS_EXIT`** ends the process with all its threads. A Shell
  [test run](#testing-an-app) reports the status from `main` or `exit`
  to its owner. Other launches discard it.
- **`SYS_CLOCK_READ`** stores microseconds: `USER_CLOCK_MONOTONIC` (0)
  since boot, `USER_CLOCK_REALTIME` (1) UTC since 1970 (`USER_ENODEV` until
  the time is known), `USER_CLOCK_PROCESS` (2) the process's CPU time,
  `USER_CLOCK_THREAD` (3) the thread's. A program can read the monotonic
  clock without a call: it is the CPU's counter (the generic timer's
  virtual count on ARM, the shifted TSC on x64 and x86) through
  `user_timer_us`.
- **`SYS_RANDOM_READ`** fills up to 256 bytes from the kernel's generator
  and may return fewer. `USER_EAGAIN`: call again; `USER_ENODEV`: the
  device has no working entropy source.

## Threads

A process has up to 128 threads (`USER_THREAD_MAX`). The first has id 1.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 3 | `SYS_THREAD_CREATE` | `struct user_thread_start *` | the new thread's id |
| 4 | `SYS_THREAD_EXIT` | | does not return |
| 5 | `SYS_THREAD_TLS` | thread pointer, completion word or 0 | 0 |
| 6 | `SYS_THREAD_SLEEP` | microseconds | 0 |
| 7 | `SYS_THREAD_WAIT` | word, expected, timeout in µs | 0 |
| 8 | `SYS_THREAD_WAKE` | word, count | threads woken |
| 9 | `SYS_THREAD_SUSPEND` | id, `struct user_thread_context *` or 0 | 0 |
| 10 | `SYS_THREAD_RESUME` | id | 0 |

- **`SYS_THREAD_CREATE`** takes `entry`, `argument` (the new thread's first
  argument register), `stack` (its lowest address) and `size` (aligned to
  `USER_STACK_ALIGN`, 4 KiB to 4 MiB, writable memory the caller mapped),
  `tls` (the thread pointer, or 0) and `completion` (a word's address, or
  0). The kernel stores the id in the completion word before the thread
  runs, and when the thread exits stores 0 there and wakes the word's
  waiters. `USER_EAGAIN`: no thread is left.
- **`SYS_THREAD_EXIT`** ends the calling thread, which is gone at once:
  there is nothing to join in the kernel and no result to collect. Whoever
  waits for a thread waits on its completion word. The process ends with
  its last thread.
- **`SYS_THREAD_TLS`** sets the caller's thread pointer (TPIDRURO on ARM32,
  TPIDR_EL0 on arm64, the FS base on x64, the GS base on x86) and, if
  given, its completion word.
- **`SYS_THREAD_SLEEP`** sleeps for at most 1,000,000 µs; more is
  `USER_EINVAL`. 0 gives up the rest of the thread's 5 ms slice.
- **`SYS_THREAD_WAIT`** is a futex wait: the thread sleeps while the
  aligned 32-bit word holds `expected`. 0 once woken, `USER_EAGAIN` if the
  word differed, `USER_ETIMEDOUT` after the timeout (at once for 0;
  `USER_THREAD_WAIT_FOREVER`, `0xffffffff`, never). **`SYS_THREAD_WAKE`**
  wakes up to `count` of a word's waiters.
- **`SYS_THREAD_SUSPEND`** stops another thread until as many
  **`SYS_THREAD_RESUME`** calls (it nests 16 deep, then `USER_EAGAIN`).
  Given a context's address, it fills in the registers the thread stopped
  with; a garbage collector scans them. Neither call takes the caller
  itself (`USER_EDEADLK`).

## Memory

Sizes are in pages. Permissions are `USER_MEMORY_READ` (1),
`USER_MEMORY_WRITE` (2) and `USER_MEMORY_EXEC` (4): 0 for no access,
otherwise with read; write with exec only in the engine's JIT window, which
apps do not have.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 11 | `SYS_MEMORY_MAP` | lower, upper, pages, flags | the address |
| 12 | `SYS_MEMORY_PROTECT` | address, pages, permissions | 0 |
| 13 | `SYS_MEMORY_UNMAP` | address, pages | 0 |
| 14 | `SYS_MEMORY_DISCARD` | address, pages | 0 |
| 15 | `SYS_MEMORY_CHECK` | address, pages | 0 if all are mapped |
| 16 | `SYS_MEMORY_INFO` | `struct user_memory_info *` | 0 |

- **`SYS_MEMORY_MAP`** maps private zeroed memory inside [lower, upper) of
  the heap. A range exactly the mapping's size places it there, where
  nothing may be mapped yet; a wider one, such as the whole heap, places it
  at the lowest fit. Its flags are the permissions and, from bit 8
  (`USER_MEMORY_ALIGN_SHIFT`), log2 of an alignment in pages, up to 18
  (`USER_MEMORY_ALIGN_MAX`, 1 GiB). `USER_ENOMEM`: no room.
- **`SYS_MEMORY_PROTECT`**, **`SYS_MEMORY_UNMAP`** and
  **`SYS_MEMORY_DISCARD`** take mapped heap pages only. Discard gives the
  pages' RAM back; they read as zero when next touched. The three pause the
  process's other threads for a moment, and a large unmapping returns once
  it is done but frees its pages a few at a time.
- **`SYS_MEMORY_INFO`** fills `page_size`, `current_pages` and `peak_pages`
  (committed), `quota_pages` and `available_pages` (the lesser of the quota
  left and free RAM).

## Files

A path is absolute and canonical (no `.` or `..`, no empty part, no
trailing `/`), 1 to 127 bytes (`USER_PATH_MAX`). Anything else is
`USER_EINVAL`.

| Path | |
| --- | --- |
| `/bin`, `/lib`, `/fonts`, `/certs` | Read-only system programs and resources. |
| `/data` | Persistent files. Each program sees its own directory. Shell sees `/data/browser`, `/data/update`, `/data/shell` and the OS settings in `/data/settings`. |
| `/apps/<id>` | Shell and the file server see the project's `bin`, `src` and `data`. A running app sees its own `data` as `/data`. |
| `/tmp` | A private RAM directory for this process, including each individual browser tab. It disappears on exit. No global path leads to it. |
| `/session` | The browser alone sees the live site-storage database and session state shared by pages in RAM. |

A process has 64 handles (`USER_FILE_HANDLE_MAX`), numbered from 1, for
files and directories together. A file on persistent SOS2 userdata holds
up to 2,147,483,647 bytes. Other writable volumes limit files to 32 MiB.
Each read or write supplies its own offset.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 17 | `SYS_FILE_OPEN` | path, length, flags | a handle |
| 18 | `SYS_FILE_CLOSE` | handle | 0 |
| 19 | `SYS_FILE_READ` | handle, buffer, size, offset | bytes read, 0 at the end |
| 20 | `SYS_FILE_WRITE` | handle, data, size, offset | bytes written |
| 21 | `SYS_FILE_SIZE` | handle | the size |
| 22 | `SYS_FILE_TRUNCATE` | handle, size | 0 |
| 23 | `SYS_FILE_SYNC` | handle | 0 |
| 24 | `SYS_FILE_NEXT` | handle, `struct user_file_entry *` | 1, or 0 at the end |
| 25 | `SYS_PATH_INFO` | path, length, `struct user_path_info *` | 0 |
| 26 | `SYS_PATH_MKDIR` | path, length | 0 |
| 27 | `SYS_PATH_REMOVE` | path, length | 0 |
| 28 | `SYS_PATH_RENAME` | path, length, new path, its length | 0 |
| 29 | `SYS_PATH_LOCK` | path, length, 1 or 0 | 0 |
| 30 | `SYS_VOLUME_INFO` | path, length, `struct user_volume_info *` | 0 |

- **`SYS_FILE_OPEN`** flags: `USER_FILE_READ` (1), `USER_FILE_WRITE` (2),
  `USER_FILE_CREATE` (4), `USER_FILE_EXCLUSIVE` (8, with create:
  `USER_EEXIST` if it is there), `USER_FILE_TRUNCATE` (16),
  `USER_FILE_DIRECTORY` (32, with read alone: a handle for
  `SYS_FILE_NEXT`). 0 means read. Create, exclusive and truncate need
  `USER_FILE_WRITE`. `USER_EMFILE`: no handle is left.
- **`SYS_FILE_READ`** and **`SYS_FILE_WRITE`** move at most 65,536 bytes
  (`USER_FILE_IO_MAX`; a larger size is `USER_EINVAL`) at the offset given,
  which for a write may lie beyond the end. `USER_FILE_END` (`0xffffffff`)
  as a write's offset appends, wherever the end is by then.
- **`SYS_FILE_SYNC`** makes a `/data` file's contents durable; so does
  closing it.
- **`SYS_FILE_NEXT`** returns a directory's entries one by one: `type`
  (`USER_PATH_FILE` 1, `USER_PATH_DIRECTORY` 2), `size` and `name`. There
  are no `.` and `..` entries. **`SYS_PATH_INFO`** fills the same type and
  size for a path.
- **`SYS_PATH_REMOVE`** removes a file or an empty directory
  (`USER_ENOTEMPTY`). **`SYS_PATH_RENAME`** moves within one volume
  (`USER_EXDEV`) and replaces a file of the new name. Neither takes `/data`
  or `/tmp` itself (`USER_EBUSY`).
- In `/tmp` a removed or replaced file stays readable through its open
  handles; in `/data` they then fail with `USER_EIO`.
- **`SYS_PATH_LOCK`** takes (1) or releases (0) a lock on a writable path.
  The kernel returns `USER_EBUSY` while another process holds
  it, `USER_EAGAIN` beyond four locks a process. Releasing commits the
  holder's writes. Taking the lock shows what others wrote. This lets web
  pages coordinate changes to the same database under `/session`.
- **`SYS_VOLUME_INFO`** fills `block_size`, `blocks`, `free_blocks`,
  `name_max` and `read_only` for the volume a path is on.

## Network

TCP connections out, by host name or dotted address. Every call returns at
once. A process has up to 8 connections (`USER_NET_HANDLE_MAX`), fewer
while many programs use the network.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 31 | `SYS_NET_INFO` | `struct user_net_info *` | 0 |
| 32 | `SYS_NET_OPEN` | host, length, port | a handle |
| 33 | `SYS_NET_CLOSE` | handle | 0 |
| 34 | `SYS_NET_READ` | handle, buffer, size | bytes read, 0 at the end |
| 35 | `SYS_NET_WRITE` | handle, data, size | bytes taken |
| 36 | `SYS_NET_STATUS` | handle, `struct user_net_status *` | 0 |

- **`SYS_NET_INFO`**: `flags` (`USER_NET_DEVICE` 1, `USER_NET_LINK` 2,
  `USER_NET_ADDRESS` 4), `mtu`, packet counts, and the IPv4 address, mask,
  gateway, DNS server and MAC address.
- **`SYS_NET_OPEN`** starts a lookup and a connection. The host is up to
  253 letters, digits, hyphens and dots (`USER_NET_HOST_MAX`).
  `USER_ENETDOWN`: no network; `USER_EAGAIN`: the process's share is in
  use, try later; `USER_EMFILE`: it has all 8.
- **`SYS_NET_STATUS`**: `state` (`USER_NET_CONNECTING` 1,
  `USER_NET_CONNECTED` 2, `USER_NET_FAILED` 3), `flags`
  (`USER_NET_READ_EOF` 1), `readable` and `writable` bytes, and `error`, a
  `USER_E*` value once failed.
- **`SYS_NET_READ`** and **`SYS_NET_WRITE`** move at most 4,096 bytes
  (`USER_NET_IO_MAX`; a larger size is `USER_EINVAL`) and may move fewer. `USER_EAGAIN`: not connected yet,
  nothing to read, or no room to write. Data already received is still
  read after the other side closed or the connection failed; then 0, or the
  failure's error.
- TLS is not the kernel's: a program links mbedTLS and verifies against
  `/certs`.

## Surface and events

A desktop process draws one surface under the top bar. The desktop lays
out in its own pixels: 480 rows, as many columns as the screen's shape
gives them (640 to 1152, 853 on a 16:9 screen), the surface the 432 rows
(`USER_SURFACE_HEIGHT`) under the top bar. The screen shows those at its
own resolution, so the surface has S times as many pixels a side, S being
the screen's rows over 480 (2.25 on a 1080-row screen): the start block
gives its width in `surface_width` and its height in `surface_height`,
fixed for the boot. The `sos2.scale=` boot argument sets another S, which
the screen scales to its own; at 1 the surface is the desktop's own pixels.
Events stay in the desktop's pixels. Each row holds `surface_width` 32-bit
`0xXXRRGGBB` pixels, top row first. The kernel ignores the top byte and
keeps a copy of the presented pixels.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 37 | `SYS_SURFACE_PRESENT` | `struct user_surface_frame *` | the start row |
| 38 | `SYS_SURFACE_KEYBOARD` | 1 or 0 | 0 |
| 39 | `SYS_EVENT_READ` | `struct user_event *`, count, timeout in µs | events stored |
| 40 | `SYS_HAPTIC_TAP` | | 0 |
| 50 | `SYS_SURFACE_MULTITOUCH` | 1 or 0 | 0 |
| 53 | `SYS_CLIPBOARD_WRITE` | text, length | 0 |
| 54 | `SYS_CLIPBOARD_READ` | buffer, size | the text's length |
| 55 | `SYS_GAMEPAD_READ` | `struct user_gamepad *`, count | slots stored |
| 58 | `SYS_TERMINAL_READ` | buffer, size, timeout in µs | bytes read |
| 59 | `SYS_TERMINAL_WRITE` | data, size | bytes accepted |
| 60 | `SYS_APP_RUN` | operation, request or result address | see below |

The [Telnet Shell](architecture.md#telnet) has zero for both surface
dimensions and reads terminal bytes with the timeout rules of
`SYS_EVENT_READ`. Writes may be partial and return zero while the send
buffer is full. A [test process](#testing-an-app) reads supplied bytes
then gets EOF immediately. Writes continue to succeed when the capture
buffer fills. Other processes get `USER_ENOSYS` from both terminal calls.

Any process can call `SYS_APP_RUN` with a null pointer and either
`USER_RUN_TESTING` (1 in a test) or `USER_RUN_INTERACTIVE` (1 in a UI
test). Both return 0 otherwise. Only Shell can use the other operations.
They use the structures in `include/user_abi.h`.

- `USER_RUN_START` copies a `struct user_run_request` identifying a staged
  program by project ID, temporary file name and SHA-256 digest, plus its
  input. Each Shell can have one outstanding run.
- `USER_RUN_START_UI` starts an interactive test. Its SDK console uses
  simulated key events for input. The app gets the surface size and a
  focus event before any simulated input.
- `USER_RUN_STATE` copies a `struct user_run_state` with logical dimensions,
  frame count, number of simulated events read, elapsed milliseconds and
  running flag. It returns 1 once the child has been reaped or 0 earlier.
- `USER_RUN_INPUT` queues one `struct user_event` in a running UI test.
  Send a key down or up (physical code 1–255, optional Shift, Ctrl, Alt
  or Meta), or a pointer press, moves and release within the surface.
  The kernel delivers the gesture as contact 0 to an app requesting raw
  touch. A full queue returns `USER_EAGAIN`.
- `USER_RUN_SCREEN` writes the latest presentation into a caller-supplied
  buffer of `width * height * 3` RGB bytes, top row first. It returns the
  frame number or `USER_EAGAIN` before the first frame. The final frame
  remains available after exit or a fault until Shell collects the result.
- `USER_RUN_POLL` returns 0 until the child has been reaped. Then it copies
  a `struct user_run_result` with termination reason, status, fault
  information, frame count, output bytes and truncation flag, consumes
  the result and returns 1.
- `USER_RUN_CANCEL` takes a null pointer and stops the child. Poll to
  collect the result. Closing Shell also stops the child.

- **`SYS_SURFACE_PRESENT`** shows a frame: `pixels`, always the address of
  a whole surface's buffer, and up to 12 rectangles of it
  (`USER_SURFACE_RECT_MAX`), which the kernel reads at their places in the
  buffer. Before them comes one optional scroll: the kept pixels inside
  `scroll.rect` move by (`dx`, `dy`), each smaller than the rectangle, and
  the rectangles then patch what the move exposed. A zero scroll rectangle
  means none, and a frame with neither a scroll nor rectangles shows the
  whole surface. The whole frame is checked before anything changes.
- A scroll of the whole surface by rows (`dx` 0) moves the start row of the
  kernel's copy (`user_start.surface`) instead of its pixels: every row
  then holds the one `dy` rows from it, and the rows it uncovers hold
  those it pushed out, for the rectangles to patch. The call returns the
  start row, 0 until such a scroll. While the display still draws the
  frame before, it returns `USER_EAGAIN`; `sos2_surface_present` presents
  again until the frame is taken.
- A process's first frame must be the whole surface. Rectangles lie inside
  the surface and are not empty (`USER_EINVAL`).
- **`SYS_SURFACE_KEYBOARD`** asks for the touch keyboard (1) or puts it
  away (0). While it is up, 218 rows of the surface show above it. A
  surface event reports the change. **Paste** beside **Hide** sends
  **Ctrl+V** to the focused program. For raw events, handle the
  `USER_EVENT_KEY` press (`USER_EVENT_DOWN`, code 47, `USER_KEY_CTRL`)
  and read the text with `sos2_clipboard_read`.
- **`SYS_SURFACE_MULTITOUCH`** opts a native app in (1) or out (0) of
  per-contact events from built-in touchscreens. Mouse and remote input
  still send pointer events.
- **`SYS_EVENT_READ`** stores up to `count` waiting events and returns how
  many. With none waiting it returns 0 at once for a timeout of 0, and
  otherwise waits for the first event, for at most the timeout
  (`USER_THREAD_WAIT_FOREVER`: for as long as it takes). The queue holds
  128. Only the program on screen gets input, and never what the top bar or
  the touch keyboard's own keys take.
- **`SYS_HAPTIC_TAP`** buzzes a phone's vibrator, once for each press the
  program was sent (four at most wait), until 250 ms after the latest.
  `USER_EAGAIN`: no press waits.
- **`SYS_CLIPBOARD_WRITE`** sets the system's one clipboard, UTF-8 text
  that every page and app shares, to `length` bytes (`USER_CLIPBOARD_MAX`,
  a megabyte, at most; 0 empties it). **`SYS_CLIPBOARD_READ`** copies up to
  `size` bytes of it and returns its whole length, which may be more: a
  program that gets more than it asked for asks again with room for all.
  Both calls require the program to be on screen and return `USER_EBUSY`
  otherwise.
- **`SYS_GAMEPAD_READ`** stores the first `count` of the USB gamepads'
  slots (`USER_GAMEPAD_MAX`, 4) and returns how many: none while the
  program is not on screen, as browsers keep pads from hidden pages. There
  is no event: a program reads as often as it draws. A pad takes the first
  free slot when it comes and keeps it until it goes.

`struct user_event` is `type`, `flags`, `modifiers`, `code`, `x`, `y`,
`delta_x`, `delta_y`:

| Type | Meaning |
| --- | --- |
| `USER_EVENT_POINTER` (1) | A finger or the mouse at (`x`, `y`) on the surface. `code` 1: pressed, 2: released, 0: moved. `flags` has `USER_EVENT_DOWN` while it is down. `USER_EVENT_CANCEL`: the gesture ended without a release (it left the surface); drop it. Moves in a row replace each other in the queue. |
| `USER_EVENT_KEY` (2) | A key of a keyboard or the touch keyboard. `code` is its physical key number, as Linux's input codes (28 Enter, 30 A). `flags`: `USER_EVENT_DOWN` for a press, with `USER_EVENT_REPEAT` when held; neither for a release. The kernel maps no layout: the program does. |
| `USER_EVENT_WHEEL` (3) | Wheel steps `delta_x`, `delta_y` (up is positive) at (`x`, `y`). |
| `USER_EVENT_FOCUS` (4) | The program gained (`USER_EVENT_FOCUSED` in `flags`) or lost the keyboard. |
| `USER_EVENT_RESET` (5) | After input loss or standby, treat all keys and buttons as released. |
| `USER_EVENT_SURFACE` (6) | What the surface is now: `x` is its width and `y` the rows in view, 432, 218 above the touch keyboard, or 0 while the surface is not on screen, when a program may skip drawing. A process's first event is one, and another comes whenever any of this changes; it is never lost to a full queue. |
| `USER_EVENT_COMMAND` (7) | A web page's: [`SYS_BROWSER_COMMAND`](#system-programs) has a command. |
| `USER_EVENT_TOUCH` (8) | A contact at (`x`, `y`) on the surface. `code` is its ID, from 0 to `USER_TOUCH_CONTACT_MAX - 1`. `DOWN` with `TOUCH_BEGIN` starts a contact, `DOWN` alone moves it, no flags release it, and `CANCEL` ends it without a release. Motion can be coalesced per ID. Release and cancellation positions are the last known points in the surface. |

`modifiers` holds `USER_KEY_SHIFT` (1), `USER_KEY_CTRL` (2), `USER_KEY_ALT`
(4), `USER_KEY_META` (8) and `USER_KEY_CAPS_LOCK` (16).

`struct user_gamepad` is `changed_us`, `flags`, `pressed`, `vendor`,
`product`, `axis_count`, `button_count`, `axes`, `buttons` and `name`, all
zeros for an empty slot. `flags` has `USER_GAMEPAD_CONNECTED`, and
`USER_GAMEPAD_STANDARD` when the controls are in the order of the
[W3C standard gamepad](https://w3c.github.io/gamepad/#remapping): 4 axes,
the left stick's X and Y and the right's, and 17 buttons, A, B, X, Y, the
bumpers, the triggers, back, start, the sticks, up, down, left, right and
home. Xbox 360-style (XInput) pads, the DualShock 4, the DualSense and
Logitech's F310, F510 and F710 in D mode are standard. Another pad has its
axes in the order of their HID usages (X, Y, Z, Rx, Ry, Rz, Slider, Dial),
then its hat switch as two, and its buttons as the HID Button page numbers
them (`USER_GAMEPAD_AXIS_MAX` and `USER_GAMEPAD_BUTTON_MAX` at most). An
axis runs from -`USER_GAMEPAD_VALUE_MAX` (left, up) to
`USER_GAMEPAD_VALUE_MAX` (32767), a button from 0 to it, and `pressed` has
a bit for each button pressed, an analogue one past 30/255 of its travel.
`changed_us` is when a value last changed, or the pad came
(`USER_CLOCK_MONOTONIC`); `vendor` and `product` are its USB ids, and
`name` its product string, UTF-8 and NUL-terminated, or empty. Rumble and
lights are not driven.

## Audio

Output streams of interleaved signed 16-bit stereo frames at 48,000 Hz
(`USER_AUDIO_RATE`), up to 8 per process and 32 in all; the kernel mixes
them. A web page opens one for each media
element and Web Audio context with sound. Every call but `SYS_AUDIO_OPEN`
names one of the process's own streams (`SYS_AUDIO_STATUS` also takes 0);
any other gives `USER_EBADF`.

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 41 | `SYS_AUDIO_WRITE` | stream, frames, their count | frames taken |
| 42 | `SYS_AUDIO_PAUSE` | stream, 1 or 0 | 0 |
| 43 | `SYS_AUDIO_FLUSH` | stream | 0 |
| 44 | `SYS_AUDIO_STATUS` | stream or 0, `struct user_audio_status *` | 0 |
| 45 | `SYS_AUDIO_CLOSE` | stream | 0 |
| 56 | `SYS_AUDIO_OPEN` | 1 or 0 | the stream |
| 57 | `SYS_AUDIO_VOLUME` | stream, 0 to `USER_AUDIO_VOLUME_MAX` | 0 |

- **`SYS_AUDIO_OPEN`** starts an empty stream, held (1) or playing (0),
  and returns its handle. `USER_EAGAIN`: this process already holds 8
  streams, or all 32 system streams are open.
- **`SYS_AUDIO_WRITE`** queues frames and returns how many it took, 0 while
  the queue (about 0.5 s) is full. It never waits.
- **`SYS_AUDIO_PAUSE`** holds (1) or resumes (0) the stream.
  **`SYS_AUDIO_FLUSH`** drops the queued frames.
- **`SYS_AUDIO_VOLUME`** scales the stream as the kernel mixes it, so the
  frames already queued change too: 0 is silent, `USER_AUDIO_VOLUME_MAX`
  (32768, a new stream's) plays them as written.
- **`SYS_AUDIO_STATUS`**: `played`, `queued`, `capacity`, `latency` (frames
  from the queue to the ear), `flags` (`USER_AUDIO_DEVICE`: something
  plays) and `display_us`. Stream 0 reports the device's figures.
- **`SYS_AUDIO_CLOSE`** ends the stream.

Without an audio device a stream plays silently at the same rate, so
`played` is a clock either way: `played - latency` frames have been heard.

## GPU

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 46 | `SYS_GPU` | operation, address or handle | by operation |

`USER_GPU_INFO` (0) returns which driver the device has: 0 none,
`USER_GPU_ADRENO` (1) on the phones, `USER_GPU_INTEL` (2) on x64 PCs with
Intel Gen9 integrated graphics. The other operations carry their driver's
name: Adreno buffers and checked command jobs (`USER_GPU_ADRENO_STATUS` to
`USER_GPU_ADRENO_WAIT`, 1-5), or Intel Gen9 buffers, PPGTT softpinned
batches and hardware contexts (`USER_GPU_INTEL_STATUS` to
`USER_GPU_INTEL_CONTEXT_DEL`, 1-7). They exist for Mesa, in the system's GL
library, which programs use through [`<sos2/gles.h>`](#sos2glesh);
`include/user_abi.h` specifies them and [GPU](gpu.md) explains them.
Without a GPU they return `USER_ENODEV`.

## System programs

| No. | Call | Arguments | Result |
| --- | --- | --- | --- |
| 47 | `SYS_UPDATE` | operation, address, size | by operation |
| 48 | `SYS_BROWSER_COMMAND` | `struct user_browser_command *` | 1, or 0 for none |
| 49 | `SYS_BROWSER_STATE` | `struct user_browser_state *` | 0 |
| 51 | `SYS_BROWSER_OPEN` | `struct user_browser_command *` | 0 |
| 52 | `SYS_BROWSER_NOTICE` | text, length | 0 |

- **`SYS_UPDATE`** installs system updates and restarts the device.
  Only Update and Shell can use it. See `include/user_abi.h` for its operations.
- **`SYS_BROWSER_COMMAND`** hands a web page what the desktop asked of it:
  `USER_BROWSER_NAVIGATE` with an address. A command event says when one
  waits. **`SYS_BROWSER_STATE`** tells the desktop the page's address and
  title for the top bar and its card. An app's title is its name, whatever
  it reports. **`SYS_BROWSER_OPEN`** opens an `http` or `https` address in a
  new page, shown, for a link to a new window or a script's window; only the
  page in view may (`USER_EBUSY` for another). **`SYS_BROWSER_NOTICE`** shows
  a line of text, `USER_BROWSER_TITLE_MAX` bytes at most, in green in the top
  bar's title place for five seconds, over whichever page is in view or the
  desktop: a finished download or a web notification. A tap on it shows the
  page that sent it.

# Part 2: writing an app

Write an app in C or [Rabbit2](rabbit2.md). Each app owns the surface below
the top bar, reads events and keeps its files in its own `/data`.

## Shell

Tap **+** in the Shell dock below the app dock. Each tap opens a new
Shell with its own working directory and private `/tmp`. Press **Home**
to leave it running, then tap its numbered tile to resume it. **Close**
or the `quit` command ends just that Shell.

Shell works without an app installation or a data disk. It starts in
`/data/shell` and can access all persistent files,
including app projects and system settings. A RAM session loses changes at
reboot. Use the on-screen or hardware keyboard or connect to a separate
[Shell over Telnet](architecture.md#telnet). Put
quotes around a path with spaces, as in `mkdir "my project"`.

The white prompt shows where you are typing. Shell shows the current
folder followed by `>`, the coding agent uses `agent>`, and Rabbit2
uses `rabbit2>` or `...` for a continuation. **Ctrl+C** discards unfinished
input and stays in the current mode. **Ctrl+D** leaves the current mode.
In the agent and Rabbit2,
`:quit` also returns to the Shell prompt in the same folder.

Shell, the agent and Rabbit2 share these editing controls.

| Action | Keys or gesture |
| --- | --- |
| Recall an older or newer entry | **Up** or **Down**, **Ctrl+P** or **Ctrl+N** |
| Page through older output on the desktop | Swipe down, roll the wheel up or press **Page Up** |
| Page toward the prompt | Swipe up, roll the wheel down or press **Page Down** |
| Move within the entry | **Left** or **Right**, **Ctrl+B** or **Ctrl+F**, or tap the text |
| Jump to the start or end | **Home** or **End**, **Ctrl+A** or **Ctrl+E** |
| Delete before or at the cursor | **Backspace** or **Delete** |
| Delete the previous word | **Ctrl+W** |
| Delete from the cursor to the start or end | **Ctrl+U** or **Ctrl+K** |

Typing inserts text at the cursor. **Down** past the newest entry restores
your unfinished draft and cursor. Press **Enter** to submit the edited copy.
Each session has its own history in memory, up to 32 entries or 64 KiB.
Leaving the agent or Rabbit2 discards its history.

The desktop Shell keeps up to 1,024 rows of earlier output. A swipe or
page key moves half the visible rows. Each wheel step moves three rows.
Tap to return to the prompt with your draft and cursor intact, or type
to continue editing. Over Telnet, use your terminal's scrollback.

| Command | What it does |
| --- | --- |
| `ls [DIR]` | List all names and sizes in a folder without pausing. Use scrollback to review long listings. |
| `cd [DIR]` | Change the current folder shown in the prompt. `cd` alone returns to `/data/shell`. |
| `mkdir DIR`, `rmdir DIR` | Create a folder or remove an empty folder. Removing the current folder returns you to its parent. |
| `df [PATH]` | Show free and total space on the volume containing a file or folder. The default is the current folder. At the root, `df` measures the data volume. |
| `edit FILE` | Open a text file up to 32 KiB. If the file is missing, Shell creates it immediately. |
| `rm FILE` | Remove a file. |
| `cp FROM TO`, `mv FROM TO` | Copy a file, or move a file or folder within a volume. Choose an unused destination name. Shell follows the current folder if you move it. |
| `create hello` | Create `/apps/hello` with the project folders and `src/app.json`. Existing projects are left alone. |
| `build hello` | Build the project and enable its dock icon, or replace the previous build. |
| `run hello [INPUT]` | [Test](#testing-an-app) the current sources with an optional line of input. Leave the installed build alone. |
| `agent hello` | [Ask a coding agent](#coding-agent) to create, edit, build and test the project. Configure it with `edit /data/settings/shell.json`. |
| `delete hello` | Erase the whole project, including source files and saved data. |
| `rabbit2` | Start the [Rabbit2 interpreter](rabbit2.md) in this folder. Type `:quit` to return to Shell. |
| `help`, `quit` | List commands or close Shell. |
| `restart` | Restart the device. |
| `try FILE [MIN]` | On an installed PC, restart into the update file's system for MIN minutes (10), then back into the installed one. See [Remote work](x64.md#remote-work). |
| `keep` | Install the system on trial. |
| `log [prev]` | On a PC, show this start's boot log, or with `prev` the one before's. |
| `loader FILE` | On an installed PC, replace SOS2's UEFI loader on the EFI system partition. |

Hold a finger on text in the browser and tap **Copy** in the side bar.
Tap **Paste** on the touch keyboard or press **Ctrl+V**. At a Shell,
agent or Rabbit2 prompt, only the first line appears. Press Enter to submit it.
In the editor, paste inserts multiple lines at the cursor using the file's
line endings. If the edit would exceed 32 KiB, the file stays unchanged.
Move with the arrow keys, or tap where the cursor should go.
Press **Ctrl+S** to save and **Ctrl+Q** to return to Shell. To discard
unsaved changes, press **Ctrl+Q** twice. On a touchscreen you can also
tap **SAVE** and **QUIT** on the status bar. The bar takes two rows on
screen and one line over Telnet.

## Testing an app

Use `run hello` to compile and run the current C or Rabbit2 sources
once. For an app that asks for a name, try `run hello "Ada Lovelace"`.
Shell adds a newline to the supplied line. Without an argument the
app gets EOF immediately. Press **Ctrl+C** to stop the run.

Shell shows the exit status, the combined output of C stdout and stderr
or Rabbit2 `print`, and any Rabbit2 error and stack trace. A native fault
reports the instruction address and, for a memory fault, the address
accessed. When TinyCC can match the instruction to C source, Shell shows
the nearby file, line and function. For output longer than 8 KiB it keeps
the first 6 KiB and last 2 KiB, with a marker in between. The runtime
skips the usual wait for a key on exit.

Each run has a separate process, an offscreen surface and fresh RAM
directories for `/data` and `/tmp`. The app cannot use saved data, the
network, the clipboard, hardware input, hardware GPU commands or audio.
The kernel stops it after three seconds of elapsed time. An app still
presenting frames or waiting for events after drawing gets a graphics
startup report. Other unfinished runs time out. Use the
[coding agent](#coding-agent) for offscreen interaction tests. Check
longer runs and device behavior by opening the app from the dock.
Use `build hello` to install directly without a test.

## Coding agent

Run `edit /data/settings/shell.json` in Shell. Set `api_base` to your
provider's URL, including its version path, and `model` to the name the
server accepts. The server must support OpenAI-compatible Chat Completions
with function calling. Choose a model that accepts images for visual tests.
This example connects from QEMU to a keyless server on the host.

```json
{
  "agent": {
    "api_base": "http://10.0.2.2:8080/v1",
    "model": "my-model"
  }
}
```

Shell appends `/chat/completions` unless the URL already ends with it.
For a provider that requires a bearer token, use HTTPS and add
`"api_key": "your-key"` alongside `"model"`. If an older file contains
`key_for`, it must match `api_base` when a key is present. Check the
provider and key together before updating or removing that field.
Plain HTTP requires an omitted or empty key and exposes source code and
prompts to the network. Use it only on a trusted link.

**The key is plain text.** FTP hides `/data/settings`. Anyone with Shell
access, including over unencrypted Telnet, can read the file. Edit secrets
on the desktop.

Press **Ctrl+S** to save and **Ctrl+Q** to leave the editor. Run
`agent hello` to open an existing app or create it on the first request.
Every launch reads the same file, regardless of the project or current
folder. Missing or invalid settings return an error at the Shell prompt.
Fix the file and run the command again. In a RAM session the file lasts
until reboot.

Give one request per line. Here is a session in a new project.

```text
agent> Make a Rabbit2 app that shows a counter and a button to increment it.
agent> Check the screen, tap the button twice and verify the count. Fix any layout or input problems and test again.
agent> Keep the count in a file so it survives closing the app.
agent> :quit
```

For C, try `agent greet` and ask `Write a C app that asks my name and says
hello. Test it with Ada and verify it prints Hello, Ada!` Press **Home**
and open the finished app from the dock. Close an
already running copy to pick up the new build.

The model can list folders and read and change text files up to 32 KiB
each in the selected project's `src`. It can request the C and Rabbit2
guides. **Your requests, requested source, compiler messages, test output,
runtime diagnostics and screenshots of the test app go to that provider.**
Back up important projects before editing. The agent has no general
Shell command tool.

Shell builds and [tests](#testing-an-app) each batch of edits. The model
can also call `run` with up to 1024 bytes of text as standard input,
including newlines. Shell replays that input on repairs in the same
request. The model gets the actual result and can edit and retry after
compiler errors, nonzero exits, faults, timeouts or failed UI checks. Shell
installs a build after exit status zero or an active graphics startup if
the requested checks pass.
The previous dock build stays in place if a test fails. Check that the
observed output meets your requirements even when the exit status is zero.

The agent sees the final frame of graphical runs. Its `ui_test` tool
starts a fresh copy of the project, sends keys, taps and single-finger
swipes, and can wait or take up to two extra screenshots. These actions
reach only the offscreen test app. Shell and other apps stay private.
Coordinates start at the top left of the image and use the app's logical
width and 432 rows, even on a scaled display. Each script can contain
16 actions with up to 2.5 seconds of scheduled delays. Playback starts
on the first frame or after 250 ms, whichever comes first.

A screenshot can sample a pixel or require a color such as `#00FF00`.
A third screenshot action must come last. It samples the automatic final
frame, so the model can check a color after a sequence of interactions.
For more checkpoints, the model can use `sample` with `x`, `y` and an
optional `color`. This checks a pixel immediately without sending an
image or using a screenshot slot. It counts toward the 16 actions.
Shell reports pixels changed between screenshots and how many input
events the app read. Unread input, a missing screen and failed color
checks fail the UI test. Shell repeats the script on repairs until the
model chooses another `run` or `ui_test`, or you start a new request.
Reading an event alone does not establish that a control works. Ask for
the specific result you expect on screen.

Shell points out gaps such as unmeasured steps and missing repeated
inputs. When a script taps the same location more than once, Shell
automatically samples that pixel after each tap settles. It adds
no inputs or images. When the same input leads to different colors
at a sampled point, Shell asks the model to review its conclusion
against your request once before finishing. It also flags possible
partial updates when part of a solid control keeps its old color, and
unmeasured steps when a sequence returns to its starting screen.
For example, a switch can toggle on every press, while a mute command
should leave audio muted on the second press. These observations guide
the model. Only an explicit color assertion makes a color mismatch
fail the test.

During a request, Shell warns when an edit leaves the screen measurements
unchanged, a compiler error recurs at another line or a previous test
result recurs with the same source.
The agent can try a different input or investigate another cause.

Only the next model request includes images from the latest test.
If the server rejects image input, Shell can retry with text and pixel
readings and omit images for the rest of the session.

- **Ctrl+C** stops a request during a test, between tools or while waiting
  for a reply. A request stops after 20 model calls, six consecutive
  failed builds or tests, or three consecutive rounds of repeated
  tool requests and results with no new evidence.
  On cancellation or failure, Shell tries to restore source changes since
  the last successful installation and clears the conversation. Closing Shell
  forcibly skips this recovery.
- `:clear` clears the agent's prompt history and starts a new conversation
  in the same project. Use it if the model's context fills up.
  Shell limits request text to 256 KiB and
  replies to 128 KiB. Each PNG has a separate 512 KiB limit before
  base64 encoding. Large images may be sent at half resolution.
- `:quit` or **Ctrl+D** returns to Shell. The agent keeps conversation
  history in memory only.

## An app's files

The directory name under `/apps` is the app ID. Use 1–15 lowercase letters,
digits or hyphens. The ID stays the same when you change the display name.

| Folder | Contents |
| --- | --- |
| `/apps/hello/src` | `app.json` and the editable source files |
| `/apps/hello/bin` | Shell builds `program` and `launcher` here. The launcher includes the display name and [icon](#app-icons). Shell can copy, move or remove either file. |
| `/apps/hello/data` | The app's persistent files, available to the running app as `/data`. If the folder is missing, the next launch creates an empty one. |

Each launch gets a fresh `/tmp`. Its contents are private to that process,
even while the app is in the background.

## Building and installing

Create an empty project in Shell. Choose `main.c` for C or `main.ra2` for
[Rabbit2](rabbit2.md). Each project needs exactly one of these files in `src`.
Both languages start at `main()`.

For a C app, enter these commands.

```text
create hello
cd /apps/hello/src
edit main.c
```

Type the following in the editor.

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

Press **Ctrl+S**, then **Ctrl+Q**. Run `build hello`, press **Home** and tap
**hello** on the dock. Every project appears,
including ones with only source files or a broken build. A muted icon
does nothing when tapped. The dock shows ten apps per page.
Tap `<` or `>` at either end of the row to turn pages. Both buttons stay
visible and dim when there is no page in that direction.

Changes to `src` leave the previous build usable. Shell can also change
`bin` directly. For example, `mv /apps/hello/bin/program /data/shell/backup`
disables **hello**. Moving it back restores the launch action. A running
app keeps its current program until it closes.

To remove only the build, run `rm /apps/hello/bin/program` and
`rm /apps/hello/bin/launcher`. The project stays on the dock.
**`delete hello` also erases all source files and saved data.**

Shell creates this `src/app.json` for the project.

```json
{
  "name": "hello",
  "icon": "h"
}
```

Use a display name of 1–12 printable ASCII characters and a character or
drawing for the [icon](#app-icons). The manifest can be up to 32 KiB.
Older projects may also specify `"libraries": []` or
`"libraries": ["terminal"]`. Both runtimes include the terminal.

For C, TinyCC compiles `main.c` and all other `.c` files directly in `src`.
Include local headers with `#include "name.h"`. Every C app uses the same
[runtime](architecture.md#native-apps) with startup code, terminal,
graphics, [OpenGL ES and EGL](#sos2glesh), the SOS2 interface, pthreads,
`mmap`, `statvfs`, `<inttypes.h>`, `<arpa/inet.h>` and the common subset
of Newlib. The compiler reads system headers from `/lib/tcc`. See
`tools/build_native_shell.py` for the on-device exports.

For Rabbit2, run `create greet`, then `edit /apps/greet/src/main.ra2`.
Enter `func main() { print("Hello"); }`, press **Ctrl+S** and **Ctrl+Q**, then
run `build greet`. Shell compiles the script and its imports to bytecode, packs
optional `src/assets/`, and links them with `/lib/tcc/rabbit2.runtime`. Press
**Home** and tap **greet** on the dock to run `main()`. Rebuild after changing
any module or asset.

## App icons

For both C and Rabbit2 apps, run `edit /apps/hello/src/app.json`, replacing
`hello` with your app ID. Set `icon` to one visible ASCII character to
draw it on a colored tile. The app ID determines the background color.

For a drawing, set the same `icon` field to an object with two fields.

- `colors` maps each printable ASCII symbol to six hexadecimal digits
  (`RRGGBB`). A dot (`.`) is reserved for transparency.
- `rows` is an array of strings forming a square grid. Each cell must
  be a dot or a symbol from `colors`. The side length must divide 48
  evenly. Shell scales the grid to 48 × 48 pixels.

Save with **Ctrl+S**, exit with **Ctrl+Q** and run `build hello`. Press
**Home** to see the icon. If the app is running, close it to see the
change. An invalid manifest leaves the previous build in place.

## How an app runs

- Tapping the icon starts the app or returns to the running instance.
  **Home** shows the desktop and leaves the app running. **Close** or a
  fault ends the app.
- `main` gets `argc` 1 and no arguments. The environment is `HOME=/data`,
  `TMPDIR=/tmp`, `LANG=C`. The working directory starts at `/`.
- Nothing is saved for the app when it ends. An app in the background is
  not stopped: it keeps running until closed, and a surface event with no
  rows in view tells it that it is off the screen. Standby freezes it.
- Shell-built C apps get a [terminal](#sos2terminalh) on their own surface
  the first time they use standard input or output. Rebuild existing apps
  with `build ID` to use it. Graphics apps that never use these streams
  keep the surface to themselves.
- `printf`, `puts`, `fprintf(stderr, ...)` and writes to descriptors 1 and 2
  share the terminal. A newline or `fflush(stdout)` shows buffered output.
  The terminal also shows pending prompts before waiting for input.
  If the app has printed since its last wait for input, returning from
  `main` or calling `exit` waits for a key before closing the app.
- `fgets`, `scanf`, `getchar` and reads from descriptor 0 use the hardware
  or touch keyboard. Edit with Backspace and press Enter to send a line,
  including its newline. Long lines are delivered in 4096-byte chunks.
  Ctrl+D sends the text so far or signals end-of-file on an empty line.
  Ctrl+C cancels the read with `EINTR`. For individual key presses, use
  `term_getchar()`.
- The usual shape is one loop: wait for events, draw what changed, present
  it. The wait is the event read itself, so an idle app does not run at
  all. Network and audio calls never wait, so one thread can serve the
  screen, the network and sound: a program with those to serve gives the
  read a timeout instead.

## A first app

```c
#include <stdlib.h>
#include <sos2.h>
#include <sos2/graphics.h>

int main(void) {
    /* The surface's pixels, which the desktop's columns and rows, where
     * the app lays out and events point, spread over. */
    unsigned width = sos2_surface_width(), height = sos2_surface_height();
    uint32_t *pixels = calloc((size_t)width * height, 4);
    struct framebuffer screen = {
        .pixels = pixels, .width = width, .height = height, .stride = width * 4,
        .format = PIXEL_ARGB8888,
        .columns = gfx_layout_columns(width, height, USER_SURFACE_HEIGHT),
        .rows = USER_SURFACE_HEIGHT};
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
            /* The rows that changed: the surface's that the square's fill. */
            uint32_t top = gfx_pixel_y(&screen, y < 4 ? 0 : (uint32_t)y - 4);
            uint32_t bottom = gfx_pixel_y(&screen, (uint32_t)y + 4);
            if (bottom > height) bottom = height;
            struct user_surface_rect rows = {0, top, width, bottom - top};
            sos2_surface_present(pixels, 0, &rows, 1);
        }
    }
}
```

## `<sos2.h>`

An app's whole system interface: its surface, its events, sound and the
network. Files, time, memory and threads are [the C library's](#the-c-library).
It also brings in `user_abi.h` for the structures and constants.

- A function is its system call's name in lower case: `SYS_NET_OPEN` is
  `sos2_net_open`.
- A function returns 0 or more, or a negative `errno` value such as
  `-EAGAIN`. None sets `errno`.

| Function | |
| --- | --- |
| `unsigned sos2_surface_width(void)`, `unsigned sos2_surface_height(void)` | The surface's size in pixels, from the start block. Both are zero in the Telnet Shell. |
| `int sos2_surface_present(pixels, scroll, rects, count)` | Shows the buffer at `pixels`: with `count` rectangles (12 at most) only those, with a scroll (or `NULL`) the rows it moved first, with neither the whole surface. Returns the start row of the kernel's copy. See [`SYS_SURFACE_PRESENT`](#surface-and-events). |
| `int sos2_surface_keyboard(int wanted)` | Raises or lowers the touch keyboard. A surface event follows when the rows in view change. |
| `int sos2_clipboard_read(char *buffer, size_t size)` | Copies up to `size` bytes of UTF-8 text without a terminator. Returns the total byte count. Pass `NULL, 0` to query the length. |
| `int sos2_clipboard_write(const char *text, size_t length)` | Replaces the system clipboard with up to `USER_CLIPBOARD_MAX` bytes of UTF-8 text (length 0 empties it). |
| `int sos2_surface_multitouch(int wanted)` | Requests or releases per-contact touchscreen input. See [surface and events](#surface-and-events). |
| `int sos2_event_read(struct user_event *events, unsigned count, uint32_t timeout_us)` | Stores up to `count` events and returns how many. With none waiting: 0 at once for a timeout of 0, else it waits up to `timeout_us`, or for `USER_THREAD_WAIT_FOREVER` until one arrives. |
| `int sos2_haptic_tap(void)` | A buzz for a press on one of the app's own buttons, until 250 ms after the latest; `-EAGAIN` when no press waits. |
| `int sos2_gamepad_read(struct user_gamepad *pads, unsigned count)` | The USB gamepads, [`SYS_GAMEPAD_READ`](#surface-and-events). |
| `int sos2_memory_info(struct user_memory_info *)` | The process's memory usage and what remains within its quota. |
| `int sos2_audio_open(int paused)` | A new sound stream, held or playing; `-EAGAIN` when all are open. |
| `int sos2_audio_write(int stream, const int16_t *frames, unsigned count)` | Queues stereo frames at 48 kHz and returns how many it took, fewer or 0 while the queue is full. |
| `int sos2_audio_pause(int stream, int paused)` | Holds or resumes the stream. |
| `int sos2_audio_flush(int stream)` | Drops the queued frames. |
| `int sos2_audio_volume(int stream, unsigned volume)` | Scales the stream as it is mixed, queued frames too: 0 silent, `USER_AUDIO_VOLUME_MAX` as written. |
| `int sos2_audio_status(int stream, struct user_audio_status *)` | What has played and what waits, or with stream 0 the device's figures; see [Audio](#audio). |
| `int sos2_audio_close(int stream)` | Ends the stream. |
| `int sos2_net_info(struct user_net_info *)` | Whether there is a network, and its addresses. |
| `int sos2_net_open(const char *host, unsigned port)` | A handle at once; ask its status until it is connected or failed. |
| `int sos2_net_close(int handle)` | Closes the connection. |
| `int sos2_net_read(int handle, void *, size_t)` | Bytes read, 0 at the end. `-EAGAIN`: nothing yet. |
| `int sos2_net_write(int handle, const void *, size_t)` | Bytes taken, up to 4,096. `-EAGAIN`: try later. |
| `int sos2_net_status(int handle, struct user_net_status *)` | Connecting, connected or failed; bytes readable and writable. |

Network handles are not file descriptors: there are no BSD sockets, no
`select`, no listening. `<arpa/inet.h>` has only the byte-order functions
and `inet_pton`. A program that waits for the network reads events with a
timeout of a few milliseconds and asks again.

For keyboard input, check `event.type == USER_EVENT_KEY` and
`event.flags & USER_EVENT_DOWN` for a press. The `code` field is a
physical key number. Common codes include Escape 1, Enter 28, A 30,
Space 57, Up 103, Left 105, Right 106 and Down 108. A pointer has
`type == USER_EVENT_POINTER` and logical coordinates `x` and `y`.
Its code is 1 for a press, 0 for motion and 2 for a release. Draw and
present the updated state before blocking for another event.

## `<sos2/graphics.h>`

An app draws into its own buffer and presents it. The header declares the
desktop's drawing code (`kernel/graphics.c`, linked into every app):

| Function | |
| --- | --- |
| `gfx_rect(fb, x, y, w, h, color)` | A filled rectangle, clipped to the buffer. |
| `gfx_text(fb, x, y, text, scale, color)` | Text in the desktop's face (DejaVu Sans Mono), its capitals about 7 × `scale` tall; a character advances 6 × `scale`. Type with fewer than 1.5 of the buffer's pixels to each of `scale`'s, or more than about 21, keeps the 5 × 7 pixel font. |
| `gfx_text_width(text, scale)` | The width `gfx_text` takes, to centre a label. |
| `gfx_text_within(fb, x, y, text, scale, color, width)` | One line, cut to what fits `width`. |
| `gfx_image(fb, x, y, width, height, pixels)` | An ARGB image; alpha below 128 is transparent. |
| `gfx_glyph(fb, x, y, width, height, c, color)` | One character in a box of the buffer's own pixels, as the terminal's cells: a line of the face, from its ascender to its descender, is the box's height. |
| `gfx_glyph_width(height)` | The width of a box `height` pixels tall that `gfx_glyph`'s characters fill side by side. |
| `gfx_layout_columns(width, height, rows)` | The columns a surface `width` × `height` pixels lays out in at `rows` rows: the desktop's. |
| `gfx_pixel_x(fb, x)`, `gfx_pixel_y(fb, y)` | The buffer's pixel where a drawing coordinate lands, as `gfx_rect` fills: the rows and columns to present. |

Describe the buffer with a `struct framebuffer` of the surface's pixels,
`sos2_surface_width()` × `sos2_surface_height()`, a stride of four times
the width and `PIXEL_ARGB8888`, and with `columns` and `rows` the desktop's
(`gfx_layout_columns(...)` × `USER_SURFACE_HEIGHT`), as in the example:
everything is then drawn in the desktop's pixels, which events give, at
the surface's own resolution. Without them it is drawn in the buffer's own
pixels. Colours are `0xRRGGBB`. Anything else an app draws itself: the
buffer is plain memory.

## `<sos2/terminal.h>`

The `terminal` library (`sdk/terminal`, `libterminal.a`) turns the surface
into a text terminal of 24 rows of cells, each 18 of the desktop's pixels
tall and a character of the desktop's face wide (`gfx_glyph_width`), at the
surface's own resolution, in 16 colours, with the keyboard
and the pointer. Rabbit2 and Shell use it. A Shell opened
over Telnet uses 80 columns and 24 rows of text without a pixel surface
or pointer. Use the C library and `<sos2.h>` for files, connections and time.

| Group | Functions |
| --- | --- |
| Start | Call `term_start()` before using the terminal directly. Standard I/O starts it automatically in Shell-built C apps. Calling `term_start()` again clears the display. |
| Keys | `term_getchar()` waits for a key; `term_keyboard()` returns one or -1. Both give ASCII or `TERM_KEY_*` codes (arrows, Home, End, Page Up and Down, Delete, Ctrl-C and others) from a US layout, and keep the touch keyboard up unless `term_touch_keyboard(0)`. |
| Paste | On the device, **Paste** or **Ctrl+V** supplies the first line as printable ASCII, with spaces for tabs and no Enter. With `term_gestures(1)`, the app receives `TERM_KEY_PASTE` and can read the whole clipboard with `sos2_clipboard_read`. Rebuild existing terminal apps to pick up this behavior. |
| Pointer | `term_mouse(&x, &y)` returns the buttons (a finger is the left one). With `term_gestures(1)`, taps and scrolls arrive as `TERM_KEY_TAP` (at `term_tap`'s cell), `TERM_KEY_SCROLL_UP`, `TERM_KEY_SCROLL_DOWN` and `TERM_KEY_RESIZE`. |
| Text | `term_size(&cols, &rows)`, `term_visible_rows()`, `term_color(fg, bg)` (`TERM_COLOR_*`), `term_cursor(col, row)`, `term_clear(row)`, `term_putchar`, `term_putchar_at`, `term_print`, `term_print_at`. |
| Prompts | `term_prompt(text)` starts a new line if needed, displays the prompt in white and switches back to light grey for input. |
| Pixels | `term_display(&width, &height)` and `term_fill(x, y, w, h, rgb)` draw under the cells, in the desktop's pixels, as `term_mouse` gives them. |
| Long work | Between `term_run(1)` and `term_run(0)` Ctrl-C sets `term_stop`; call `term_poll()` now and then to show output and read input. |

## `<sos2/gles.h>`

For a C app in Shell, include `<sos2.h>` and `<sos2/gles.h>` in
`src/main.c` and run `build ID` as usual. No `app.json` change is needed.
Programs built with the host SDK link `-lgles`. Both use the same
[Mesa library](gpu.md#the-gl-library) for OpenGL ES and EGL 1.5.
The phones use Adreno (OpenGL ES 3.0) and x64 PCs with Intel Gen9
integrated graphics use iris (OpenGL ES 3.2) when available. QEMU, other
PCs and the tablet use softpipe on the CPU (OpenGL ES 3.1). After making
the context current, `glGetString(GL_RENDERER)` identifies the renderer.

The header includes `<EGL/egl.h>`, `<EGL/eglext.h>` and `<GLES3/gl32.h>`.
All EGL 1.5 and OpenGL ES 3.2 core functions link. Check the context's
version before using newer features. Use `eglGetProcAddress` for extensions.

An app draws offscreen and shows the frame on its SOS2 surface.

1. Get the display with `eglGetDisplay(EGL_DEFAULT_DISPLAY)` and call
   `eglInitialize`.
2. Call `eglChooseConfig` with `EGL_SURFACE_TYPE` set to `EGL_PBUFFER_BIT`
   and `EGL_RENDERABLE_TYPE` set to `EGL_OPENGL_ES3_BIT`. The default
   asks for windows, which SOS2 lacks. Call `eglCreateContext` with
   `EGL_CONTEXT_CLIENT_VERSION` set to 3, then `eglMakeCurrent` with
   `EGL_NO_SURFACE` for both surfaces.
3. Bind a framebuffer object and attach a `GL_RGBA8` renderbuffer the
   size of the app surface. Set `glViewport(0, 0, width, height)` and draw.
4. Call `sos2_gles_read(pixels, width, height)` to read the bound
   framebuffer into the app's buffer, top row first, in `0xaarrggbb`
   format. On success (0), call `sos2_surface_present(pixels, NULL, NULL, 0)`.
   A GL error returns `-EIO`.

A context and its framebuffer cost a few MiB of the process's memory (with
a 256 × 256 one, the app included: about 6 MiB on the Nexus 5's Adreno, 8
on ARM32's softpipe, 11 on 64-bit softpipe). Each thread makes its own context
current, as EGL has it. Softpipe interprets shaders: see
[GPU](gpu.md#webgl) for what it and the Adrenos manage.

## `<sos2/system.h>`

What the engine, Update and libraries such as Mesa (through the GL
library's imports) and SQLite use beneath the C library. An app has no use
for it unless it brings such a library. Its functions follow `<sos2.h>`'s
rules.

| Function | |
| --- | --- |
| `const struct user_start *sos2_start(void)` | The [start block](#a-process). |
| `int sos2_terminal_read(void *data, unsigned size, uint32_t timeout_us)`, `int sos2_terminal_write(const void *data, unsigned size)` | Character streams for the [Telnet Shell](architecture.md#telnet) and app tests. See [surface and events](#surface-and-events). |
| `int sos2_app_run(unsigned operation, void *argument)` | [Test process control](#surface-and-events) for Shell and a test mode query for app runtimes. |
| `void sos2_memory_sync(const void *code, size_t size)` | Makes code just written visible to every CPU, for a JIT (64-bit systems only). |
| `int sos2_thread_wait(uint32_t *word, uint32_t expected, uint32_t timeout_us)` | Futex wait: 0, `-EAGAIN` or `-ETIMEDOUT`. |
| `int sos2_thread_wake(uint32_t *word, unsigned count)` | Wakes a word's waiters. |
| `int sos2_thread_suspend(pthread_t, struct user_thread_context *)`, `int sos2_thread_resume(pthread_t)` | Stop another thread, with its registers if a context is given, and let it go on. |
| `int sos2_path_lock(const char *path, int locked)` | [`SYS_PATH_LOCK`](#files). |
| `int sos2_path_absolute(const char *path, char out[USER_PATH_MAX + 1])` | A path made absolute and canonical, as the C library does before every file call. |
| `int sos2_gpu(unsigned operation, uintptr_t argument)` | [`SYS_GPU`](#gpu). |
| `int sos2_update(unsigned operation, void *data, uint32_t size)` | [`SYS_UPDATE`](#system-programs), available only to Update and Shell. |
| `int sos2_browser_command(struct user_browser_command *)`, `int sos2_browser_state(const struct user_browser_state *)`, `int sos2_browser_open(const struct user_browser_command *)`, `int sos2_browser_notice(const char *, size_t)` | The engine's, [above](#system-programs); an app gets no commands and keeps its name for a title, but may open pages and show notices. |

`struct sos2_device` with `sos2_device_register` lets a library serve a
device path such as
`/dev/dri/renderD128` inside the process (`open`, `ioctl`, `mmap`), which
is how Mesa finds a DRM device.

## The C library

The host SDK has Newlib's full C library and `libm`. Shell's C apps
can use the [subset linked into their runtime](#building-and-installing).
The SDK provides the POSIX interfaces below at the source level. SOS2
has no process creation, signals, pipes, sockets or dynamic loading
(`dlopen` always fails). The system's GL library is the only shared
library. Programs reach it through `libgles`.

| Area | Works | Notes |
| --- | --- | --- |
| Files | `open`, `close`, `read`, `write`, `pread`, `pwrite`, `lseek`, `fstat`, `stat`, `lstat`, `fsync`, `ftruncate`, `sync`, `dup`, `dup2`, `fcntl` (`F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`, `F_SETFD`, `F_GETFL`), and `fopen` and the rest of `stdio` over them | 64 open files and directories. `open` takes `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_APPEND`, `O_DIRECTORY`, `O_CLOEXEC`; other flags fail with `ENOTSUP`. The file limit is 2,147,483,647 bytes on persistent SOS2 userdata and 32 MiB on other writable volumes. The library keeps each descriptor's offset, so `lseek` makes no call except from the end, and `pread` and `pwrite` make one. |
| Paths | `mkdir`, `rmdir`, `unlink`, `rename`, `access`, `realpath`, `chdir`, `getcwd`, `statvfs`, `opendir`, `readdir`, `closedir` | Relative paths and `.`/`..` are resolved by the library; a path is at most 127 bytes once absolute. No links, owners or modes: `link` and `readlink` fail. |
| Time | `clock_gettime` and `clock_getres` (`CLOCK_MONOTONIC`, `CLOCK_REALTIME`, `CLOCK_PROCESS_CPUTIME_ID`, `CLOCK_THREAD_CPUTIME_ID`), `gettimeofday`, `time`, `nanosleep`, `usleep`, `sleep`, `times`, `getrusage` | The wall clock is UTC, with no time zones, and fails with `ENODEV` until the device has learned the time. Microsecond resolution. |
| Memory | `malloc` and family, `posix_memalign`, `mmap`, `munmap`, `mprotect`, `madvise(MADV_DONTNEED)`, `msync`, `mincore` | `mmap` is private only: anonymous memory (`MAP_ALIGNED(n)` aligns it to 2^n bytes), or a file read into memory. No `MAP_SHARED`, no `MAP_FIXED`; an address is a hint. `malloc`'s own area is 48 MiB on the 32-bit systems, 512 MiB on the others, and never shrinks. |
| Threads | `pthread_create`, `join`, `detach`, `exit`, `self`, `once`, attributes (stack, stack size, detach state), keys (64), mutexes (recursive or not; `timedlock`), condition variables (with `pthread_condattr_setclock`), read-write locks, barriers; `<semaphore.h>`; `sched_yield`; C11 `_Thread_local` | A stack is 512 KiB unless set, 4 MiB at most, with guard pages. 128 threads at once. No cancellation, and `pthread_sigmask` does nothing. |
| Other | `getentropy` (256 bytes a call), `sysconf` (page size, CPUs, open files, threads, memory), `getpid`, `poll`, `isatty`, `abort`, `exit` and `atexit` | `poll` reports every open descriptor ready and otherwise only sleeps. `syslog` discards. `getuid` and its kin return 0. |

C++ (libstdc++ with exceptions, threads and thread-local storage) is part
of the SDK, through `sdk/sos2-<arch>.cmake`, and the engine uses it.
Shell's TinyCC compiler accepts C.

## Limits

| | |
| --- | --- |
| App id / name | 15 / 12 characters |
| [Icon](#app-icons) | 48 × 48 pixels, one character or a square drawing |
| Package | Up to 2,147,483,647 bytes on provisioned userdata, within available space |
| Apps in the dock | Ten per page. Use `<` and `>` to see more projects. |
| Shells in the dock | Up to nine per page. **+** follows the open Shells and comes first on an empty dock. |
| Surface | 640-1152 × 432 pixels; 218 rows above the touch keyboard |
| Rectangles a frame | 12 |
| Queued events | 128 |
| Gamepads | 4, USB |
| Memory | 544 MiB (32-bit), 1 GiB (64-bit), within free RAM |
| Threads | 128 |
| Open files and directories | 64 |
| Path | 127 bytes |
| Native file | Persistent SOS2 userdata up to 2,147,483,647 bytes, other writable volumes up to 32 MiB |
| One file read or write call | 65,536 bytes (`read` and `write` repeat it) |
| Connections | 8, TCP out |
| One network read or write | 4,096 bytes |
| Audio | Up to 8 streams per process (32 in all), 48 kHz 16-bit stereo, 0.5 s queued each |
| Sleep in one call | 1 s (`nanosleep` repeats it) |
| Random bytes a call | 256 |
