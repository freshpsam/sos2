#ifndef SOS2_GPU_CLIENT_H
#define SOS2_GPU_CLIENT_H
#include "vm.h"
#include "user_abi.h"
/* SYS_GPU for one process (kernel/protection/gpu_client.c), whose page is
 * slot. *state starts null; close releases the page's context and resources
 * on process exit. */
struct gpu_client;
int gpu_client_call(struct gpu_client **state, struct vm_space *space, unsigned slot, uint32_t op,
                    user_ptr address, uint32_t size);
void gpu_client_close(struct gpu_client **state);
/* USER_GPU_A3XX_WAIT, in the syscall path rather than on the service worker
 * (process.c): 0 when the job has run, a negative error, or 1 when the
 * thread is to wait for *fence until *deadline, which gpu_client_passed
 * then answers. gpu_client_poll, each turn of the kernel's loop, follows
 * the GPU. Elsewhere WAIT is USER_ENODEV, every fence has passed and the
 * poll does nothing. */
int gpu_client_wait(const struct gpu_client *state, const struct vm_space *space, user_ptr address,
                    uint32_t size, uint32_t *fence, uint64_t *deadline);
bool gpu_client_passed(const struct gpu_client *state, uint32_t fence);
void gpu_client_poll(void);
/* Pages the GPU service keeps for good, so they do not count as a process
 * page leak: virgl backing after an unconfirmed reset, or the Adreno
 * service's ring and tables once it has started. */
unsigned gpu_client_quarantined_pages(void);
#endif
