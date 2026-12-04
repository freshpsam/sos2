#ifndef SOS2_REDMI2_ADRENO_H
#define SOS2_REDMI2_ADRENO_H
#include <stdbool.h>
/* Called once while the loading screen is still visible: the A306 started,
 * its tile memory's self test run and the GPU off again, for the GPU service
 * to run pages' jobs on (gpu.c). Missing firmware or a failed test leaves
 * pages' WebGL on the CPU. */
void redmi2_adreno_init(void);
/* The GPU is off: the service has stopped it, it failed or never started.
 * Whole-chip sleep waits for it, as Linux suspends KGSL first. */
bool redmi2_adreno_resting(void);
#endif
