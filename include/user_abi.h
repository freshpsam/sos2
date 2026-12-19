#ifndef SOS2_USER_ABI_H
#define SOS2_USER_ABI_H
/* The interface between the kernel and the programs it runs: the address
 * window, the system calls, and the constants and structures that cross
 * them. Names are USER_<OBJECT>_<NAME> and struct user_<object>_<noun>, and a
 * call is SYS_<OBJECT>_<VERB>; docs/manual.md describes them all.
 *
 * The user address window. A 64-bit system's (__LP64__: AArch64 and x64)
 * lies above 4 GiB, where truncating an address to 32 bits faults instead of
 * reaching other memory. */
#ifdef __LP64__
#define USER_BASE       0x1000000000
#define USER_END        0x1100000000
#define USER_IMAGE_BASE 0x1010000000
#define USER_IMAGE_END  0x1020000000
/* The engine's JIT window: the only pages that may be writable and executable
 * at once, and only in web page processes. */
#define USER_JIT_BASE     0x1020000000
#define USER_JIT_END      0x1024000000
#define USER_STACK_BOTTOM 0x10ffb80000
#define USER_STACK_TOP    0x10fff80000
#define USER_HEAP_BASE    0x1040000000
#define USER_HEAP_END     0x10e0000000
#elif defined(__i386__)
/* x86 maps the kernel and RAM below 2 GiB where they lie and its devices
 * from 3 GiB, so the window is the GiB between (arch/x64/mmu.c): every user
 * address is above INT32_MAX, which the SDK's syscall results allow for. */
#define USER_BASE         0x80000000u
#define USER_END          0xc0000000u
#define USER_IMAGE_BASE   0x81000000u
#define USER_IMAGE_END    0x8c000000u
#define USER_STACK_BOTTOM 0xbfd80000u
#define USER_STACK_TOP    0xbff80000u
#define USER_HEAP_BASE    0x8c000000u
#define USER_HEAP_END     0xbf000000u
/* No JIT window: JavaScriptCore runs its C interpreter on x86. */
#define USER_JIT_BASE     USER_HEAP_BASE
#define USER_JIT_END      USER_HEAP_BASE
#else
/* ARM32 maps the kernel and RAM where they lie, so the window ends where
 * QEMU's RAM starts (the Redmi 2's starts at 0x80000000). */
#define USER_BASE         0x10000000u
#define USER_END          0x40000000u
#define USER_IMAGE_BASE   0x11000000u
#define USER_IMAGE_END    0x18000000u
#define USER_STACK_BOTTOM 0x3fd80000u
#define USER_STACK_TOP    0x3ff80000u
#define USER_HEAP_BASE    0x18000000u
#define USER_HEAP_END     0x3f000000u
/* No JIT window: JavaScriptCore runs its interpreter on ARM32, so no page is
 * ever writable and executable. */
#define USER_JIT_BASE     USER_HEAP_BASE
#define USER_JIT_END      USER_HEAP_BASE
#endif
/* The system's GL library, /lib/gles (sdk/gles): OpenGL ES and EGL,
 * which the kernel maps below the image window into every program, its code
 * shared, its data each process's own; the start block's library field says
 * where its header lies. Its thread-local variables are the USER_TLS_LIBRARY
 * bytes next to the thread pointer, which every program's TLS leaves free
 * (after an ARM TCB, below an x64 or x86 thread pointer), aligned to
 * USER_TLS_ALIGN like the programs' own (sdk/runtime/linker-arm32.ld and the
 * others). */
#define USER_LIBRARY_BASE USER_BASE
#define USER_LIBRARY_END  USER_IMAGE_BASE
#define USER_TLS_LIBRARY  256u
#define USER_TLS_ALIGN    16u
/* A process's surface as the kernel holds it (user_start.surface): mapped
 * read-only between the heap and the stack. */
#define USER_SURFACE_BASE USER_HEAP_END
#define USER_SURFACE_END  USER_STACK_BOTTOM

/* The system calls. The number goes in r7 (arm64: x8, x64: rax, x86: eax),
 * up to four arguments in r0-r3 (x0-x3; rdi, rsi, rdx, r10; ebx, ecx, edx,
 * esi), and the result comes back in the first argument's register: 0 or
 * more, or a negative USER_E* value. */
#define SYS_PROCESS_EXIT     0 /* signed 32-bit status */
#define SYS_CLOCK_READ       1 /* USER_CLOCK_*, uint64_t *microseconds */
#define SYS_RANDOM_READ      2 /* buffer, size (256 at most) */
#define SYS_THREAD_CREATE    3 /* struct user_thread_start *: the thread's id */
#define SYS_THREAD_EXIT      4
#define SYS_THREAD_TLS       5  /* thread pointer, completion word or 0 */
#define SYS_THREAD_SLEEP     6  /* microseconds (a second at most); 0 yields */
#define SYS_THREAD_WAIT      7  /* word, expected value, timeout in microseconds */
#define SYS_THREAD_WAKE      8  /* word, threads to wake: how many woke */
#define SYS_THREAD_SUSPEND   9  /* id, struct user_thread_context * or 0 */
#define SYS_THREAD_RESUME    10 /* id */
#define SYS_MEMORY_MAP       11 /* lower, upper, pages, flags: the address */
#define SYS_MEMORY_PROTECT   12 /* address, pages, USER_MEMORY_* */
#define SYS_MEMORY_UNMAP     13 /* address, pages */
#define SYS_MEMORY_DISCARD   14 /* address, pages */
#define SYS_MEMORY_CHECK     15 /* address, pages */
#define SYS_MEMORY_INFO      16 /* struct user_memory_info * */
#define SYS_FILE_OPEN        17 /* path, length, USER_FILE_*: the handle */
#define SYS_FILE_CLOSE       18 /* handle */
#define SYS_FILE_READ        19 /* handle, buffer, size, offset: bytes read */
#define SYS_FILE_WRITE       20 /* handle, data, size, offset or USER_FILE_END */
#define SYS_FILE_SIZE        21 /* handle */
#define SYS_FILE_TRUNCATE    22 /* handle, size */
#define SYS_FILE_SYNC        23 /* handle */
#define SYS_FILE_NEXT        24 /* handle, struct user_file_entry *: 1, or 0 at the end */
#define SYS_PATH_INFO        25 /* path, length, struct user_path_info * */
#define SYS_PATH_MKDIR       26 /* path, length */
#define SYS_PATH_REMOVE      27 /* path, length */
#define SYS_PATH_RENAME      28 /* path, length, new path, its length */
#define SYS_PATH_LOCK        29 /* path, length, 1 or 0 */
#define SYS_VOLUME_INFO      30 /* path, length, struct user_volume_info * */
#define SYS_NET_INFO         31 /* struct user_net_info * */
#define SYS_NET_OPEN         32 /* host, length, port: the handle */
#define SYS_NET_CLOSE        33 /* handle */
#define SYS_NET_READ         34 /* handle, buffer, size: bytes read */
#define SYS_NET_WRITE        35 /* handle, data, size: bytes taken */
#define SYS_NET_STATUS       36 /* handle, struct user_net_status * */
#define SYS_SURFACE_PRESENT  37 /* struct user_surface_frame * */
#define SYS_SURFACE_KEYBOARD 38 /* 1 or 0 */
#define SYS_EVENT_READ       39 /* struct user_event *, count, timeout: how many */
#define SYS_HAPTIC_TAP       40
#define SYS_AUDIO_WRITE      41 /* stream, frames, count: frames taken */
#define SYS_AUDIO_PAUSE      42 /* stream, 1 or 0 */
#define SYS_AUDIO_FLUSH      43 /* stream */
#define SYS_AUDIO_STATUS     44 /* stream or 0, struct user_audio_status * */
#define SYS_AUDIO_CLOSE      45 /* stream */
#define SYS_GPU              46 /* USER_GPU_*, argument */
#define SYS_UPDATE           47 /* USER_UPDATE_*, address, size */
#define SYS_BROWSER_COMMAND  48 /* struct user_browser_command *: 1, or 0 for none */
#define SYS_BROWSER_STATE    49 /* const struct user_browser_state * */
#define SYS_SURFACE_MULTITOUCH 50 /* 1 or 0, native apps */
#define SYS_BROWSER_OPEN     51 /* const struct user_browser_command *: a new page */
#define SYS_BROWSER_NOTICE   52 /* text, length (USER_BROWSER_TITLE_MAX at most) */
#define SYS_CLIPBOARD_WRITE  53 /* text, length (USER_CLIPBOARD_MAX at most) */
#define SYS_CLIPBOARD_READ   54 /* buffer, size: the text's whole length */
#define SYS_GAMEPAD_READ     55 /* struct user_gamepad *, count: how many stored */
#define SYS_AUDIO_OPEN       56 /* 1 or 0: the stream */
#define SYS_AUDIO_VOLUME     57 /* stream, 0 to USER_AUDIO_VOLUME_MAX */
/* Character streams for Telnet Shells and Shell's test processes. */
#define SYS_TERMINAL_READ    58 /* buffer, size, timeout: bytes read */
#define SYS_TERMINAL_WRITE   59 /* data, size: bytes taken */
#define SYS_APP_RUN          60 /* USER_RUN_*, request or result */

#define USER_RUN_START       1
#define USER_RUN_POLL        2
#define USER_RUN_CANCEL      3
#define USER_RUN_TESTING     4 /* whether the caller is a test process */
#define USER_RUN_STATE       5 /* user_run_state, 1 when POLL can collect */
#define USER_RUN_INPUT       6 /* enqueue one user_event for this test */
#define USER_RUN_SCREEN      7 /* width * height * 3 RGB bytes, returns frame number */
#define USER_RUN_START_UI    8 /* like START, with interactive terminal input */
#define USER_RUN_INTERACTIVE 9 /* whether this test uses simulated UI input */
#define USER_RUN_INPUT_MAX   1024u
#define USER_RUN_OUTPUT_MAX  8192u
#define USER_RUN_TAIL        2048u /* last bytes retained on truncation */
#define USER_RUN_TIMEOUT_US  3000000u

#define USER_RUN_EXITED      0
#define USER_RUN_FAULT       1
#define USER_RUN_TIMEOUT     2
#define USER_RUN_CANCELLED   3
#define USER_RUN_LOAD_FAILED 4
#define USER_RUN_GRAPHICS    5 /* still presenting or waiting for events */

/* Errors: the C library's errno values, negated (the same in the four
 * builds; sdk/runtime/system.c checks them against <errno.h>). */
#define USER_ENOENT       (-2)
#define USER_ESRCH        (-3)
#define USER_EIO          (-5)
#define USER_EBADF        (-9)
#define USER_EAGAIN       (-11)
#define USER_ENOMEM       (-12)
#define USER_EFAULT       (-14)
#define USER_EBUSY        (-16)
#define USER_EEXIST       (-17)
#define USER_EXDEV        (-18)
#define USER_ENODEV       (-19)
#define USER_ENOTDIR      (-20)
#define USER_EISDIR       (-21)
#define USER_EINVAL       (-22)
#define USER_EMFILE       (-24)
#define USER_EFBIG        (-27)
#define USER_ENOSPC       (-28)
#define USER_EROFS        (-30)
#define USER_EDEADLK      (-45)
#define USER_ENOSYS       (-88)
#define USER_ENOTEMPTY    (-90)
#define USER_ENAMETOOLONG (-91)
#define USER_ECONNRESET   (-104)
#define USER_ECONNREFUSED (-111)
#define USER_ECONNABORTED (-113)
#define USER_ENETUNREACH  (-114)
#define USER_ENETDOWN     (-115)
#define USER_ETIMEDOUT    (-116)
#define USER_EHOSTUNREACH (-118)

/* SYS_CLOCK_READ's clocks, in microseconds: since the boot; since 1970
 * (USER_ENODEV until the system knows the time); the CPU time of the
 * process's threads; the calling thread's. */
#define USER_CLOCK_MONOTONIC 0u
#define USER_CLOCK_REALTIME  1u
#define USER_CLOCK_PROCESS   2u
#define USER_CLOCK_THREAD    3u

/* Threads per process: a page's GC markers, compiler threads, image decoders,
 * audio and media threads and its sites' workers, of which some pages start
 * dozens. A thread that exits is gone at once: its completion word, which
 * SYS_THREAD_CREATE set to its id, becomes 0 and its waiters wake. */
#define USER_THREAD_MAX 128u
/* A thread's stack pointer and stack size alignment. */
#if defined(__LP64__) || defined(__i386__)
#define USER_STACK_ALIGN 16u
#else
#define USER_STACK_ALIGN 8u
#endif
/* A timeout that never comes, for SYS_THREAD_WAIT and SYS_EVENT_READ. */
#define USER_THREAD_WAIT_FOREVER 0xffffffffu

/* Each process's memory: 544 MiB on ARM32 (its whole mapping window) and x86,
 * or 1 GiB for the 64-bit engine, whose pages take more (wider objects, a
 * committed JIT pool and structure heap). Heavy sites need most of it:
 * Reddit's page passes 135 MiB on ARM32 and 340 MiB on AArch64 within two
 * minutes, and YouTube playing a video holds 475 MiB on ARM32 (481 MiB at its
 * peak) and 581 MiB on AArch64. */
#ifdef __LP64__
#define USER_MEMORY_QUOTA 262144u
#else
#define USER_MEMORY_QUOTA 139264u
#endif
/* SYS_MEMORY_MAP places pages in [lower, upper), within the heap or the JIT
 * window: a range of exactly the pages asked for places them there, a wider
 * one where they first fit. Its flags are these permissions and, from
 * USER_MEMORY_ALIGN_SHIFT, log2 of the mapping's alignment in pages, up to
 * USER_MEMORY_ALIGN_MAX (1 GiB). */
#define USER_MEMORY_READ        1u
#define USER_MEMORY_WRITE       2u
#define USER_MEMORY_EXEC        4u
#define USER_MEMORY_ALIGN_SHIFT 8u
#define USER_MEMORY_ALIGN_MAX   18u

/* Files. A handle has no offset: reads and writes name theirs, and
 * USER_FILE_END as a write's appends. File sizes fit a signed 32-bit result. */
#define USER_FILE_HANDLE_MAX 64u
#define USER_FILE_IO_MAX     65536u /* bytes a read or a write */
#define USER_FILE_READ       1u
#define USER_FILE_WRITE      2u
#define USER_FILE_CREATE     4u
#define USER_FILE_EXCLUSIVE  8u
#define USER_FILE_TRUNCATE   16u
#define USER_FILE_DIRECTORY  32u /* a directory, for SYS_FILE_NEXT */
#define USER_FILE_END        0xffffffffu
/* Paths: an address and a length, absolute, of USER_PATH_MAX bytes at most. */
#define USER_PATH_MAX       127u
#define USER_PATH_FILE      1u
#define USER_PATH_DIRECTORY 2u

/* TCP connections, private to each process and never blocking. Addresses are
 * four network-order bytes. */
#define USER_NET_HANDLE_MAX 8u
#define USER_NET_HOST_MAX   253u
#define USER_NET_IO_MAX     4096u /* bytes a read or a write */
#define USER_NET_DEVICE     1u    /* user_net_info.flags */
#define USER_NET_LINK       2u
#define USER_NET_ADDRESS    4u
#define USER_NET_CONNECTING 1u /* user_net_status.state */
#define USER_NET_CONNECTED  2u
#define USER_NET_FAILED     3u
#define USER_NET_READ_EOF   1u /* user_net_status.flags */

/* The desktop lays out in 480 rows: a process's surface is its
 * USER_SURFACE_HEIGHT rows below the top bar, as many columns wide as the
 * screen's shape gives (853 on a 16:9 screen, 804 on the tablet), and events
 * count in those columns and rows. Its pixels (user_start.surface_width by
 * surface_height) cover that area at up to the screen's own resolution, 1920
 * by 972 on a 1080-row screen, or are its columns and rows at sos2.scale=1. */
#define USER_SURFACE_HEIGHT    432u
#define USER_SURFACE_WIDTH_MIN 640u
#define USER_SURFACE_WIDTH_MAX 1152u
#define USER_SURFACE_RECT_MAX  12u

/* Events (struct user_event). Key codes are the virtio-input physical key
 * numbers; layouts and text belong to the program, not the kernel.
 * POINTER: x, y, code 1 for a press, 2 for a release and 0 for a move, DOWN
 * while it is held, CANCEL when the gesture is taken away. KEY: code, DOWN
 * and REPEAT. WHEEL: x, y and the deltas. FOCUS: FOCUSED says whether keys
 * come here now. RESET: events were lost, so forget every held key and
 * button. SURFACE: x is the surface's columns and y its rows in view, fewer
 * while the touch keyboard is up and 0 while the surface is not on screen.
 * A process gets one before any other event and whenever one of these
 * changes.
 * COMMAND: SYS_BROWSER_COMMAND has one. TOUCH: x, y on the surface and
 * code is the contact ID. DOWN|TOUCH_BEGIN starts it, DOWN moves it, no
 * flags release it, and CANCEL ends it without a release. */
#define USER_EVENT_POINTER    1u
#define USER_EVENT_KEY        2u
#define USER_EVENT_WHEEL      3u
#define USER_EVENT_FOCUS      4u
#define USER_EVENT_RESET      5u
#define USER_EVENT_SURFACE    6u
#define USER_EVENT_COMMAND    7u
#define USER_EVENT_TOUCH      8u
#define USER_EVENT_DOWN       1u /* flags */
#define USER_EVENT_REPEAT     2u
#define USER_EVENT_CANCEL     4u
#define USER_EVENT_FOCUSED    8u
#define USER_EVENT_TOUCH_BEGIN 16u
#define USER_TOUCH_CONTACT_MAX 10u /* TOUCH codes run from 0 to this minus 1 */
#define USER_KEY_SHIFT        1u /* modifiers */
#define USER_KEY_CTRL         2u
#define USER_KEY_ALT          4u
#define USER_KEY_META         8u
#define USER_KEY_CAPS_LOCK    16u

/* Audio: output streams of interleaved signed 16-bit stereo frames at
 * USER_AUDIO_RATE, up to 8 per process and 32 system-wide; the
 * kernel mixes the streams. OPEN starts one, empty, held (1) or playing (0),
 * and returns its handle; it lasts until SYS_AUDIO_CLOSE. WRITE queues up to
 * count frames and returns how many it took, never blocking (0 while the
 * queue is full); FLUSH drops the queued frames; PAUSE holds the stream (1)
 * or resumes it (0). VOLUME scales the stream as the kernel mixes it, the
 * frames already queued too, from 0 (silent) to USER_AUDIO_VOLUME_MAX (as
 * written, a new stream's). STATUS of stream 0 gives the device's figures.
 * Without an audio device a stream still plays, silently, at the same rate. */
#define USER_AUDIO_RATE       48000u
#define USER_AUDIO_CHANNELS   2u
#define USER_AUDIO_DEVICE     1u /* user_audio_status.flags: a device plays the streams */
#define USER_AUDIO_VOLUME_MAX 32768u

/* The system's clipboard: UTF-8 text shared by foreground pages and apps
 * (background processes receive USER_EBUSY). */
#define USER_CLIPBOARD_MAX (1u << 20)

/* USB gamepads (struct user_gamepad), each in the slot it took when it came,
 * the first free one, until it goes. An axis runs from
 * -USER_GAMEPAD_VALUE_MAX (left, up) to USER_GAMEPAD_VALUE_MAX, a button from
 * 0 to it. A pad with USER_GAMEPAD_STANDARD has the W3C standard gamepad's 4
 * axes and 17 buttons in its order; another has its axes in the order of
 * their HID usages (X, Y, Z, Rx, Ry, Rz, Slider, Dial), then its hat switch
 * as two axes, and its buttons as the HID Button page numbers them. */
#define USER_GAMEPAD_MAX        4u
#define USER_GAMEPAD_AXIS_MAX   10u
#define USER_GAMEPAD_BUTTON_MAX 32u
#define USER_GAMEPAD_NAME_MAX   51u
#define USER_GAMEPAD_VALUE_MAX  32767
#define USER_GAMEPAD_CONNECTED  1u /* user_gamepad.flags */
#define USER_GAMEPAD_STANDARD   2u

#define USER_BROWSER_URL_MAX   2047u
#define USER_BROWSER_TITLE_MAX 127u
#define USER_BROWSER_NAVIGATE  1u

/* The engine options a web page starts with (user_start.options): the
 * sos2.jsc= boot argument's value, NUL-terminated, at most this many bytes
 * with the NUL. */
#define USER_START_OPTIONS_MAX 128u

#ifndef __ASSEMBLER__
#include <stdint.h>

/* A user address, and the ABI's pointer-sized fields: 32 bits on ARM32 and
 * x86, 64 bits on 64-bit systems. Structures the kernel fills hold no
 * padding. */
#ifdef __LP64__
typedef uint64_t user_ptr;
#else
typedef uint32_t user_ptr;
#endif

/* What a process starts with: its first argument register points to this, on
 * the first thread's stack. The first thread's id is 1. */
struct user_start {
    user_ptr stack, stack_size; /* the first thread's */
    user_ptr options;           /* a web page's engine options, or 0 */
    uint32_t process;           /* the process id */
    uint32_t cpus;              /* CPUs that run threads */
    uint32_t surface_width, surface_height; /* its pixels, zero for the remote Shell */
    uint32_t counter_frequency; /* x64 and x86: the time counter's; 0 on ARM */
#ifdef __LP64__
    uint32_t reserved;
#endif
    user_ptr library;           /* the GL library's header, or 0 */
    /* The surface's pixels as SYS_SURFACE_PRESENT left them, read-only:
     * surface_width by surface_height, at USER_SURFACE_BASE, or 0. Its rows
     * begin at the start row SYS_SURFACE_PRESENT returns and wrap: row y
     * is row (start + y) % surface_height here. */
    user_ptr surface;
};

/* Only a staged /apps/<id>/bin/.XXXXXX with the expected digest can run.
 * The kernel owns a copy of the input from START through process cleanup. */
struct user_run_request {
    char id[16], file[8];
    uint8_t sha256[32];
    uint32_t size;
    char input[USER_RUN_INPUT_MAX];
};

struct user_run_result {
    user_ptr pc, address;       /* faulting instruction and memory address */
    uint32_t reason, vector;
    int32_t status;
    uint32_t frames, size, truncated;
    char output[USER_RUN_OUTPUT_MAX];
};

/* SCREEN and INPUT share logical surface coordinates, origin at top left.
 * STATE and SCREEN remain available until POLL consumes the result. */
struct user_run_state {
    uint32_t width, height, frames, delivered;
    uint32_t elapsed_ms, running;
};

#if defined(__x86_64__) || defined(__i386__)
/* The x86 counter is the TSC shifted right by this (arch/x64), so that its
 * frequency fits 32 bits for any TSC; a process gets that frequency in its
 * start block, since x86 has nothing to read it from. */
#define USER_COUNTER_SHIFT 4
#endif
/* Microseconds from a generic timer count. The kernel's clock and wait
 * deadlines and the SDK's CLOCK_MONOTONIC both convert with it, so they agree. */
static inline uint64_t user_timer_us(uint64_t ticks, uint32_t frequency) {
    return (ticks / frequency) * 1000000 + (ticks % frequency) * 1000000 / frequency;
}

struct user_thread_start {
    user_ptr entry, argument, stack, size, tls, completion;
};

/* The registers: on arm64 x0-x30, sp, pc and pstate, then v0-v31 (two words
 * each), FPSR and FPCR; on x64 rdi, rsi, rdx, r10, r8, r9, rax, rbx, rcx,
 * rbp, r11 and r12-r15 (arch/x64/include/arch/context.h), sp, pc and
 * rflags, then xmm0-xmm15 (two words each) and MXCSR; on x86 ebx, ecx, edx,
 * esi, edi, ebp and eax, esp, eip and eflags, then xmm0-xmm7 and MXCSR; on
 * ARM32 r0-r12, sp, lr, pc and cpsr. */
#ifdef __aarch64__
struct user_thread_context {
    uint64_t r[31], sp, pc, pstate;
    uint64_t v[64];
    uint32_t fpsr, fpcr;
};
#elif defined(__x86_64__)
struct user_thread_context {
    uint64_t r[15], sp, pc, flags;
    uint64_t xmm[32];
    uint32_t mxcsr, padding;
};
#elif defined(__i386__)
struct user_thread_context {
    uint32_t r[7], sp, pc, flags;
    uint64_t xmm[16];
    uint32_t mxcsr, padding;
};
#else
struct user_thread_context {
    uint32_t r[13], sp, lr, pc, cpsr;
};
#endif

struct user_memory_info {
    uint32_t page_size, current_pages, peak_pages, quota_pages, available_pages;
};

struct user_path_info {
    uint32_t type, size; /* USER_PATH_FILE or USER_PATH_DIRECTORY */
};

struct user_file_entry {
    uint32_t type, size;
    char name[128];
};

struct user_volume_info {
    uint32_t block_size, blocks, free_blocks, name_max, read_only;
};

struct user_net_info {
    uint32_t flags, mtu, rx_packets, tx_packets;
    uint8_t address[4], mask[4], gateway[4], dns[4], mac[6], reserved[2];
};

struct user_net_status {
    uint32_t state, flags, readable, writable;
    int32_t error; /* USER_NET_FAILED: a USER_E* value */
};

/* SYS_NET_OPEN accepts DNS labels with an optional final root dot.
 * Configuration readers can check a name before attempting a connection. */
static inline int user_net_host_valid(const char *host, unsigned length) {
    if (!length || length > USER_NET_HOST_MAX) return 0;
    unsigned label = 0;
    for (unsigned i = 0; i < length; ++i) {
        char ch = host[i];
        if (ch == '.') {
            if (!label || host[i - 1] == '-') return 0;
            label = 0;
            continue;
        }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              (ch == '-' && label))) return 0;
        if (++label > 63) return 0;
    }
    return host[length - 1] != '-';
}

struct user_surface_rect {
    uint32_t x, y, width, height;
};

/* The pixels of rect move by (dx, dy) within it. A scroll of the whole
 * surface by (0, dy) moves its start row instead (user_start.surface), and
 * then every row y holds what row (y - dy) % height held, the rows it
 * uncovers too; other scrolls leave the pixels they uncover as they were. */
struct user_surface_scroll {
    struct user_surface_rect rect;
    int32_t dx, dy;
};

/* SYS_SURFACE_PRESENT: one retained scroll, then count rectangles copied from
 * pixels, a buffer of the surface's size (0xXXRRGGBB, the top byte ignored,
 * rows the surface's width apart). A zero scroll rectangle scrolls nothing, and a frame with
 * neither a scroll nor rectangles presents the whole surface. The kernel
 * checks the entire frame before changing the surface it keeps (which the
 * process reads at user_start.surface). A process's first frame must be the
 * whole surface. Returns the surface's start row (user_start.surface), 0
 * until a scroll of the whole surface. USER_EAGAIN: the display is still
 * drawing the frame before; present again shortly (sos2_surface_present
 * does). */
struct user_surface_frame {
    user_ptr pixels;
    uint32_t count;
    struct user_surface_scroll scroll;
    struct user_surface_rect rects[USER_SURFACE_RECT_MAX];
};

struct user_event {
    uint32_t type, flags, modifiers, code;
    int32_t x, y, delta_x, delta_y;
};

struct user_audio_status {
    uint64_t played;   /* frames of this stream played since it started */
    uint32_t queued;   /* frames waiting to play */
    uint32_t capacity; /* the queue's size in frames */
    uint32_t latency;  /* frames between leaving the queue and being heard */
    uint32_t flags;
    /* About how long, in microseconds, a frame the page on screen presents
     * takes to show on it: video meant for a moment is presented that much
     * before it, to be seen with its sound. 0 until the kernel knows. */
    uint32_t display_us;
    /* 0: the 64-bit field's alignment would otherwise end the structure in
     * padding, which the kernel copies out without writing. */
    uint32_t reserved;
};

/* A gamepad's slot, all zeros while none is in it. pressed has a bit for each
 * button pressed, an analogue one past 30/255 of its travel; changed_us is
 * when a value last changed, or the pad came (USER_CLOCK_MONOTONIC). vendor
 * and product are its USB ids, name its product string, UTF-8 and
 * NUL-terminated, or empty. */
struct user_gamepad {
    uint64_t changed_us;
    uint32_t flags, pressed;
    uint16_t vendor, product, axis_count, button_count;
    int16_t axes[USER_GAMEPAD_AXIS_MAX];
    uint16_t buttons[USER_GAMEPAD_BUTTON_MAX];
    char name[USER_GAMEPAD_NAME_MAX + 1];
};

/* The desktop issues commands to a web page, which reads its own; what a page
 * publishes of itself is for show, never permission. */
struct user_browser_command {
    uint32_t action;
    char url[USER_BROWSER_URL_MAX + 1];
};

struct user_browser_state {
    char url[USER_BROWSER_URL_MAX + 1], title[USER_BROWSER_TITLE_MAX + 1];
};

/* SYS_GPU(operation, argument): the phones' Adreno 3xx (the Nexus 5's
 * A330 and the Redmi 2's A306), run for pages through Mesa's freedreno,
 * which sdk/drm/drm.c serves an msm render node. USER_GPU_INFO answers
 * USER_GPU_ADRENO where the other operations work and 0 where there is no
 * GPU.
 * Each page has its own GPU address space, and a buffer has one address,
 * the same for the page and the GPU. Command buffers are copied into kernel
 * memory and checked (include/adreno_check.h) before the GPU runs them, and
 * tile memory is wiped before another page's jobs. Jobs run in order, each
 * page's one after another, and a job's fence counts its page's
 * submissions. A hung or erring GPU is reset and the job runs once more; a
 * job that fails again, or that the GPU faults on, counts in the page's
 * faults (faults: all pages'), and the other pages' jobs carry on.
 * STATUS fills struct user_gpu_adreno_status. NEW makes a zeroed buffer of
 * size bytes, mapped read-write, and fills in its handle and address. CLOSE
 * (the handle as the address) ends the handle; the buffer stays mapped until
 * the jobs submitted before have run, then is unmapped and freed. SUBMIT
 * copies, checks and queues a job and fills in its fence; USER_EAGAIN means
 * the page's queue is full: wait for its oldest job and submit again;
 * USER_EFBIG, more commands than a job holds; USER_EINVAL, commands the
 * checker refused. WAIT waits up to timeout_us for a fence, or with fence 0
 * for the last job that listed a buffer: 0 once it has run, else
 * USER_ETIMEDOUT (at once with a zero timeout). */
#define USER_GPU_INFO               0
#define USER_GPU_ADRENO             1 /* USER_GPU_INFO's answer */
#define USER_GPU_ADRENO_STATUS      1
#define USER_GPU_ADRENO_NEW         2
#define USER_GPU_ADRENO_CLOSE       3
#define USER_GPU_ADRENO_SUBMIT      4
#define USER_GPU_ADRENO_WAIT        5
#define USER_GPU_ADRENO_HANDLE_MAX  4096u /* buffers a page */
#define USER_GPU_ADRENO_COMMAND_MAX 64u   /* command buffers a job */
#define USER_GPU_ADRENO_BUFFER_MAX  (32u * 1024u * 1024u)
#define USER_GPU_ADRENO_PAGE_MAX    (64u * 1024u * 1024u) /* bytes a page's buffers */

struct user_gpu_adreno_status {
    uint32_t gpu_id, chip_id, gmem_size, max_frequency, faults, page_faults, retired;
};

struct user_gpu_adreno_buffer {
    uint32_t size, handle;
    user_ptr address;
};

/* A command buffer: bytes (a multiple of 4) at offset in a buffer. */
struct user_gpu_adreno_command {
    uint32_t handle, offset, bytes;
};

/* commands: struct user_gpu_adreno_command[command_count]; buffers: the
 * handles of the buffers the job uses (uint32_t[buffer_count]), for WAIT. */
struct user_gpu_adreno_submit {
    user_ptr commands, buffers;
    uint32_t command_count, buffer_count, fence;
};

struct user_gpu_adreno_wait {
    uint32_t fence, handle, timeout_us;
};

/* Intel Gen9 integrated GPUs on x64 PCs (Skylake, Kaby Lake, Coffee Lake,
 * Comet Lake), run for pages through Mesa's iris, which sdk/drm/drm.c serves
 * an i915 PCI render node. USER_GPU_INFO answers USER_GPU_INTEL where the
 * operations below work. Each page has its own 48-bit PPGTT and one or more
 * hardware LRC contexts (created with CONTEXT_NEW; 0 is the default context);
 * buffers are allocated from kernel memory, mapped RW in the process, and
 * softpinned at user-chosen 48-bit GPU virtual addresses in SUBMIT. */
#define USER_GPU_INTEL             2 /* USER_GPU_INFO's answer */
#define USER_GPU_INTEL_STATUS      1
#define USER_GPU_INTEL_NEW         2
#define USER_GPU_INTEL_CLOSE       3
#define USER_GPU_INTEL_SUBMIT      4
#define USER_GPU_INTEL_WAIT        5
#define USER_GPU_INTEL_CONTEXT_NEW 6
#define USER_GPU_INTEL_CONTEXT_DEL 7
#define USER_GPU_INTEL_HANDLE_MAX  4096u
#define USER_GPU_INTEL_OBJECT_MAX  1024u
#define USER_GPU_INTEL_CONTEXT_MAX 16u
#define USER_GPU_INTEL_BUFFER_MAX  (64u * 1024u * 1024u)
#define USER_GPU_INTEL_PAGE_MAX    (256u * 1024u * 1024u)
#define USER_GPU_INTEL_OBJ_WRITE   1u

struct user_gpu_intel_status {
    uint32_t vendor_id, device_id, revision, timestamp_frequency;
    uint32_t slice_mask, subslice_mask, eu_total;
    uint32_t max_slices, max_subslices, max_eus_per_subslice;
    uint8_t subslice_masks[4];
    uint8_t eu_masks[16];
    uint64_t gtt_size;
    uint32_t faults, page_faults, retired;
};

struct user_gpu_intel_buffer {
    uint32_t size, handle;
    user_ptr address;
};

/* One buffer object referenced by a batch, softpinned at gpu_address in the
 * page's 48-bit PPGTT. */
struct user_gpu_intel_object {
    uint32_t handle, flags;
    uint64_t gpu_address;
};

/* objects: struct user_gpu_intel_object[object_count]; batch_handle must
 * appear in objects and its batch_offset + batch_len must lie within it. */
struct user_gpu_intel_submit {
    uint32_t ctx_id, batch_handle, batch_offset, batch_len;
    user_ptr objects;
    uint32_t object_count, fence;
};

struct user_gpu_intel_wait {
    uint32_t fence, handle, timeout_us;
};

/* SYS_UPDATE(operation, address, size) is reserved for Update and Shell. BEGIN takes
 * the first USER_UPDATE_HEADER bytes of the device's system update. WRITE
 * takes the rest in order, at most USER_UPDATE_WRITE_MAX at a time. FINISH,
 * repeated while it returns USER_EAGAIN, verifies and installs the boot image.
 * USER_UPDATE_INSTALLS indicates a writable installed system. CANCEL
 * drops the caller's unfinished file, as when its download failed, and
 * leaves USER_UPDATE_IDLE. Once a system update writes the boot image, it
 * finishes even if Update closes, and BEGIN, CANCEL and RESTART return
 * USER_EBUSY until it has. RESTART restarts the device; DOWNLOAD restarts it
 * into its bootloader's download mode, where INFO's USER_UPDATE_DOWNLOAD_MODE
 * says it can (the Galaxy Tab A7 Lite's), and returns USER_ENODEV elsewhere.
 * INFO fills struct user_update_info, whose board names the device as its
 * system updates do (include/system_store.h). Address and size are 0 where
 * unused. A failure leaves USER_UPDATE_FAILED and a message.
 *
 * An installed x64 PC also tries systems (include/boot/pc_image.h): TRY,
 * size its minutes (1 to 1440), checks a received file as FINISH would and
 * has the next start, only, run it from where it was staged, restarting
 * into the installed system at the deadline (INFO's USER_UPDATE_TRIAL) or
 * after a panic. KEEP, repeated while it returns USER_EAGAIN, installs the
 * system on trial. LOG and LOG_PREVIOUS copy this start's log, or the one
 * before's, into the buffer, returning its length. LOADER replaces SOS2's
 * UEFI loader with the file at address, an x64 EFI application of at most
 * USER_UPDATE_LOADER_MAX bytes. They return USER_ENODEV elsewhere. */
#define USER_UPDATE_INFO      0
#define USER_UPDATE_BEGIN     1
#define USER_UPDATE_WRITE     2
#define USER_UPDATE_FINISH    3
#define USER_UPDATE_RESTART   4
#define USER_UPDATE_CANCEL    7
#define USER_UPDATE_DOWNLOAD  8
#define USER_UPDATE_TRY       9
#define USER_UPDATE_KEEP      10
#define USER_UPDATE_LOG       11
#define USER_UPDATE_LOG_PREVIOUS 12
#define USER_UPDATE_LOADER    13
#define USER_UPDATE_LOADER_MAX 131072u
#define USER_UPDATE_HEADER    4096u
#define USER_UPDATE_WRITE_MAX 65536u
/* States: RECEIVING after BEGIN; WRITING while FINISH writes a system
 * update's boot image, then CHECKING while it reads it back; DONE once the
 * system update is installed. */
#define USER_UPDATE_IDLE      0
#define USER_UPDATE_RECEIVING 1
#define USER_UPDATE_CHECKING  2
#define USER_UPDATE_WRITING   3
#define USER_UPDATE_DONE      4
#define USER_UPDATE_FAILED    5
/* user_update_info.flags: this boot installs files, else BEGIN refuses them;
 * an installed system update waits for a restart; DOWNLOAD works here. */
#define USER_UPDATE_INSTALLS      1u
#define USER_UPDATE_RESTART_DUE   2u
#define USER_UPDATE_DOWNLOAD_MODE 4u
#define USER_UPDATE_TRIAL         8u
/* An app's ELF machine and the ABI revision it was built against. */
#define USER_ABI_REVISION 5
#if defined(__arm__)
#define USER_ABI_MACHINE 40u
#elif defined(__aarch64__)
#define USER_ABI_MACHINE 183u
#elif defined(__x86_64__)
#define USER_ABI_MACHINE 62u
#elif defined(__i386__)
#define USER_ABI_MACHINE 3u
#else
#error Unsupported SOS2 architecture
#endif
#define USER_ABI_VERSION ((USER_ABI_MACHINE << 16) | USER_ABI_REVISION)

struct user_update_info {
    uint32_t state, flags, done, total; /* done/total: bytes of the state's work */
    char release[48];                   /* the running release, or empty */
    char message[64];                   /* what failed, or the state's detail */
    char board[16];                     /* the device's, as its system updates name it */
};

#endif
#endif
