#include "gpu_client.h"

/* SYS_GPU where no GPU serves pages: everywhere but the phones (Adreno,
 * gpu_adreno.c) and x64 PCs (Intel Gen9, gpu_intel.c). */
#if !defined(SOS2_GPU_ADRENO) && !defined(SOS2_GPU_INTEL)
int gpu_client_call(struct gpu_client **state, struct vm_space *space, uint32_t op,
                    user_ptr address) {
    (void)state;
    (void)space;
    (void)address;
    return op == USER_GPU_INFO ? 0 : USER_ENODEV;
}

void gpu_client_close(struct gpu_client **state) { *state = 0; }

unsigned gpu_client_kept_pages(void) { return 0; }

int gpu_client_wait(const struct gpu_client *state, const struct vm_space *space, user_ptr address,
                    uint32_t *fence, uint64_t *deadline) {
    (void)state;
    (void)space;
    (void)address;
    (void)fence;
    (void)deadline;
    return USER_ENODEV;
}

bool gpu_client_passed(const struct gpu_client *state, uint32_t fence) {
    (void)state;
    (void)fence;
    return true;
}

void gpu_client_poll(void) { }
#endif
