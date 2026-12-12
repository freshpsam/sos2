#ifndef SOS2_SYSTEM_H
#define SOS2_SYSTEM_H
/* What the engine, Update and libraries such as Mesa and SQLite use
 * beneath the C library; apps use <sos2.h>. As there, a function returns 0
 * or more, or a negative errno value, and none sets errno. */
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/types.h>
#include <sos2.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The block the kernel started the process with (include/user_abi.h): the
 * first thread's stack, a web page's engine options, the process id, the CPU
 * count and the surface's size. */
const struct user_start *sos2_start(void);

/* The remote Shell's character stream. Read waits like sos2_event_read.
 * Write returns how many bytes were queued, zero while the client is slow. */
int sos2_terminal_read(void *data, unsigned size, uint32_t timeout_us);
int sos2_terminal_write(const void *data, unsigned size);

int sos2_memory_info(struct user_memory_info *info);
#ifdef __LP64__
/* Makes code written at [code, code + size) visible to instruction fetch on
 * every CPU, as a JIT needs after writing code (ARM32 and x86 run none). */
void sos2_memory_sync(const void *code, size_t size);
#endif

/* Futex-style wait: sleeps while *word equals expected, for at most
 * timeout_us microseconds (USER_THREAD_WAIT_FOREVER: no limit). Returns 0
 * once woken, -EAGAIN if *word differed, or -ETIMEDOUT. */
int sos2_thread_wait(uint32_t *word, uint32_t expected, uint32_t timeout_us);
/* Wakes at most count threads waiting on word. */
int sos2_thread_wake(uint32_t *word, unsigned count);
/* Stops another thread of the process until as many resumes, for the
 * engine's stop-the-world collector; with a context, fills in the registers
 * the thread stopped with. */
int sos2_thread_suspend(pthread_t thread, struct user_thread_context *context);
int sos2_thread_resume(pthread_t thread);

/* Locks a writable path. Pass 0 to release the lock. At most
 * one process holds a path, a process at most four, and a lock ends with its
 * process. Taking a lock reopens this process's open file if another process
 * wrote it since; releasing one commits this process's writes. -EBUSY while
 * another process holds it, -EAGAIN when no lock is left. SQLite uses this
 * for databases that the pages sharing the browser profile open together. */
int sos2_path_lock(const char *path, int locked);
/* The absolute form of a path, as the C library hands it to the kernel:
 * relative to the working directory, without "." and ".." components. The
 * path need not exist. */
int sos2_path_absolute(const char *path, char out[USER_PATH_MAX + 1]);

/* SYS_GPU, Mesa's: argument is a structure's address, or a handle for
 * USER_GPU_ADRENO_CLOSE. */
int sos2_gpu(unsigned operation, uintptr_t argument);
/* Only Update can call SYS_UPDATE. The size counts bytes at data and is 0 for
 * USER_UPDATE_INFO, which fills a struct user_update_info there. -EAGAIN while
 * USER_UPDATE_FINISH has more to do. */
int sos2_update(unsigned operation, void *data, uint32_t size);
/* The engine's: 1 with the desktop's waiting command (a command event told
 * of it), 0 without one; the page's address, title and progress for the
 * desktop; an address the page in view opens in a new page
 * (USER_BROWSER_NAVIGATE); and a line of text, length bytes
 * (USER_BROWSER_TITLE_MAX at most), the top bar shows for a few seconds
 * whichever page is in view, a tap on it showing this page. */
int sos2_browser_command(struct user_browser_command *command);
int sos2_browser_state(const struct user_browser_state *state);
int sos2_browser_open(const struct user_browser_command *command);
int sos2_browser_notice(const char *text, size_t length);
/* The browser sets the system clipboard (UTF-8, at most USER_CLIPBOARD_MAX
 * bytes, 0 empties it). The shared read call is in <sos2.h>. */
int sos2_clipboard_write(const char *text, size_t length);
/* The USB gamepads' first count slots (USER_GAMEPAD_MAX at most) into pads,
 * and how many it filled: none while the process is not on screen. There is
 * no event: a program polls, as often as it draws. */
int sos2_gamepad_read(struct user_gamepad *pads, unsigned count);

/* Devices served in user space. A library registers a path such as
 * /dev/dri/renderD128, normally from a constructor. open() of that path calls
 * the device's open and returns a descriptor; dup() and fcntl(F_DUPFD) share
 * its open description, and release runs after the last descriptor closes.
 * ioctl() and non-anonymous mmap() of the descriptor reach the device, and so
 * does munmap() of addresses the device's mmap returned. The operations
 * answer those C library calls, so unlike the functions here they return -1
 * (NULL for open, MAP_FAILED for mmap) with errno set on failure. */
struct sos2_device {
    const char *path;
    void *(*open)(int flags);
    void (*release)(void *state);
    int (*ioctl)(void *state, unsigned long request, void *argument);
    void *(*mmap)(void *state, size_t length, int prot, int flags, off_t offset);
    /* Returns 1 when address was one of the device's mappings, else 0. */
    int (*munmap)(void *state, void *address, size_t length);
};

/* -EEXIST for a path already registered, -ENOMEM when no place is left. */
int sos2_device_register(const struct sos2_device *device);
#ifdef __cplusplus
}
#endif
#endif
