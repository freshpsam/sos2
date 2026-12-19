#ifndef SOS2_H
#define SOS2_H
/* An app's whole system interface: its surface, its events, sound and the
 * network. Files, time, memory and threads are the C library's. Each function
 * is its system call's name in lower case (include/user_abi.h) and returns 0
 * or more, or a negative errno value such as -EAGAIN; none sets errno. */
#include <stddef.h>
#include <stdint.h>
#include <user_abi.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The surface's pixels across and down, the same for the whole boot: its part
 * of the screen at up to the screen's own resolution (user_abi.h), while the
 * app lays out and events count in the desktop's columns and
 * USER_SURFACE_HEIGHT rows (gfx_layout_columns, <sos2/graphics.h>). Both are
 * zero in the Telnet Shell. Read from the start block without a system call. */
unsigned sos2_surface_width(void);
unsigned sos2_surface_height(void);
/* Shows pixels, the whole surface's (width * height of them, 0xXXrrggbb, the
 * top byte ignored). With rectangles of pixels (USER_SURFACE_RECT_MAX at
 * most) only those changed; with a scroll the rows it names moved first.
 * Neither: the whole surface changed. Returns the surface's start row
 * (user_abi.h), 0 unless the whole surface scrolled, or a negative USER_E*
 * value. */
int sos2_surface_present(const uint32_t *pixels, const struct user_surface_scroll *scroll,
                         const struct user_surface_rect *rects, unsigned count);
/* Asks for the touch keyboard (1) or lets it go (0). A surface event follows
 * when the rows in view change. */
int sos2_surface_keyboard(int wanted);
/* Native apps can request per-contact USER_EVENT_TOUCH from built-in
 * touchscreens. Mouse and remote input still arrive as USER_EVENT_POINTER. */
int sos2_surface_multitouch(int wanted);
/* Fills up to count events and returns how many. With none waiting it
 * returns 0 at once for a timeout of 0, else waits up to timeout_us
 * microseconds (USER_THREAD_WAIT_FOREVER: until one arrives). A new process
 * finds a surface event waiting. */
int sos2_event_read(struct user_event *events, unsigned count, uint32_t timeout_us);
/* Paste on the touch keyboard sends Ctrl+V. Read up to size bytes of UTF-8
 * text. The result is the whole clipboard length, which may be larger.
 * Write replaces the clipboard (UTF-8, at most USER_CLIPBOARD_MAX bytes;
 * length 0 empties it). */
int sos2_clipboard_read(char *buffer, size_t size);
int sos2_clipboard_write(const char *text, size_t length);
/* A short buzz of the phone's vibrator, for a finger landing on one of the
 * app's own buttons: once for each press the app was sent (four at most
 * wait), until 250 ms after the latest. -EAGAIN when no press waits for it. */
int sos2_haptic_tap(void);
/* The USB gamepads' first count slots (USER_GAMEPAD_MAX at most) into pads,
 * and how many it filled: none while the process is not on screen. There is
 * no event: a program polls, as often as it draws. */
int sos2_gamepad_read(struct user_gamepad *pads, unsigned count);
/* The process's memory usage and what remains within its quota. */
int sos2_memory_info(struct user_memory_info *info);

/* Sound: streams of USER_AUDIO_RATE Hz, USER_AUDIO_CHANNELS interleaved
 * signed 16-bit samples a frame, which the kernel mixes. Open returns a
 * stream, held (paused) or playing, or -EAGAIN when every stream is taken;
 * it lasts until close. Write returns the frames taken, fewer than count
 * (or 0) while the stream's queue is full. Volume scales the stream as it
 * is mixed, the frames already queued too: 0 is silent, USER_AUDIO_VOLUME_MAX
 * (a new stream's) as written. Status of stream 0 reports the device's
 * figures. */
int sos2_audio_open(int paused);
int sos2_audio_write(int stream, const int16_t *frames, unsigned count);
int sos2_audio_pause(int stream, int paused);
int sos2_audio_flush(int stream);
int sos2_audio_volume(int stream, unsigned volume);
int sos2_audio_status(int stream, struct user_audio_status *status);
int sos2_audio_close(int stream);

/* The network: TCP connections by host name or address, USER_NET_HANDLE_MAX
 * a process. No call blocks. Open returns a handle at once: ask status until
 * its state is USER_NET_CONNECTED or USER_NET_FAILED (its error is a negative
 * errno value). Read and write move at most USER_NET_IO_MAX bytes a call and
 * may move fewer; -EAGAIN means try again after a sleep. Read returns 0 at
 * the end of the stream. Close ends the connection gracefully when it can. */
int sos2_net_info(struct user_net_info *info);
int sos2_net_open(const char *host, unsigned port);
int sos2_net_close(int handle);
int sos2_net_read(int handle, void *buffer, size_t size);
int sos2_net_write(int handle, const void *data, size_t size);
int sos2_net_status(int handle, struct user_net_status *status);
#ifdef __cplusplus
}
#endif
#endif
