#ifndef SOS2_INTEL_GPU_H
#define SOS2_INTEL_GPU_H
#include <stdbool.h>
#include <stdint.h>
#include "user_abi.h"

/* Intel Gen9 integrated GPU hardware interface (boards/pc/gpu_intel.c) for
 * the kernel GPU service (kernel/gpu/intel.c): Skylake, Kaby Lake,
 * Coffee Lake and Comet Lake Core GPUs (LLC-coherent, Execlists on RCS0,
 * 48-bit 4-level PPGTT, UEFI GOP framebuffer left untouched). All calls run
 * on CPU 0. */

struct intel_gpu_progress {
    uint32_t seqno;
    bool idle;
    bool fault;
};

struct intel_ppgtt;
struct intel_hw_ctx;

bool intel_gpu_available(void);
/* What the hardware has; the counts of faults and jobs are the service's. */
void intel_gpu_info(struct user_gpu_intel_status *info);
bool intel_gpu_init_hw(void);
void intel_gpu_idle(void);
/* Stops the job that runs. False: the engine would not reset, and may still
 * use that job's memory. */
bool intel_gpu_reset(void);

struct intel_ppgtt *intel_ppgtt_create(void);
void intel_ppgtt_destroy(struct intel_ppgtt *ppgtt);
/* Frees a page the GPU reached through ppgtt, unless the engine may still use
 * it after a failed reset: then it stays allocated for the boot
 * (intel_gpu_kept_pages), as do ppgtt and its contexts once destroyed. */
void intel_ppgtt_free_page(const struct intel_ppgtt *ppgtt, void *page);
bool intel_ppgtt_map(struct intel_ppgtt *ppgtt, uint64_t gpu_va, const uintptr_t *phys_pages,
                     unsigned count, bool writable);
void intel_ppgtt_unmap(struct intel_ppgtt *ppgtt, uint64_t gpu_va, unsigned count);

struct intel_hw_ctx *intel_ctx_create(struct intel_ppgtt *ppgtt, uint32_t hw_id);
void intel_ctx_destroy(struct intel_hw_ctx *ctx);
void intel_ctx_reset_state(struct intel_hw_ctx *ctx);

bool intel_gpu_submit(struct intel_hw_ctx *ctx, uint64_t batch_gpu_va, uint32_t seqno);
void intel_gpu_progress(struct intel_gpu_progress *out);
unsigned intel_gpu_kept_pages(void);
#endif
