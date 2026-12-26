#include "client.h"

/* SYS_GPU where no GPU serves pages. */
int gpu_client_call(struct gpu_client **, struct vm_space *, uint32_t op,
                    user_ptr) {
    return op == USER_GPU_INFO ? 0 : USER_ENODEV;
}

void gpu_client_close(struct gpu_client **state) { *state = 0; }

unsigned gpu_client_kept_pages(void) { return 0; }

int gpu_client_wait(const struct gpu_client *, const struct vm_space *, user_ptr,
                    uint32_t *, uint64_t *) {
    return USER_ENODEV;
}

bool gpu_client_passed(const struct gpu_client *, uint32_t) {
    return true;
}

void gpu_client_poll(void) { }
