#ifndef SOS2_GPU_CLIENT_H
#define SOS2_GPU_CLIENT_H
#include "memory/vm.h"
#include "user_abi.h"
/* SYS_GPU for one process: the phones' Adrenos (adreno.c), a PC's Intel GPU
 * (intel.c), nothing elsewhere (none.c), as kernel/build.mk chooses. *state
 * starts null; close releases the page's buffers and jobs on process exit. */
struct gpu_client;
int gpu_client_call(struct gpu_client **state, struct vm_space *space, uint32_t op,
                    user_ptr address);
void gpu_client_close(struct gpu_client **state);
/* USER_GPU_WAIT, in the syscall path rather than on the service worker
 * (syscall.c): 0 when the job has run, a negative error, or 1 when the
 * thread is to wait for *fence until *deadline, which gpu_client_passed
 * then answers. gpu_client_poll, each turn of the kernel's loop, follows
 * the GPU. Elsewhere WAIT is USER_ENODEV, every fence has passed and the
 * poll does nothing. */
int gpu_client_wait(const struct gpu_client *state, const struct vm_space *space, user_ptr address,
                    uint32_t *fence, uint64_t *deadline);
bool gpu_client_passed(const struct gpu_client *state, uint32_t fence);
void gpu_client_poll(void);
/* Pages the GPU service keeps for good, so they do not count as a process
 * page leak: the Adreno service's ring and tables once it has started. */
unsigned gpu_client_kept_pages(void);
#endif
