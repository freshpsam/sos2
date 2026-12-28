#pragma once

#include <cstddef>

namespace JSC {

// MarkedBlocks on SOS2. mimalloc serves a block aligned beyond its slice (8 KiB)
// from a mapping of its own, with a page header and alignment slack: 32 KiB of
// addresses per 16 KiB block. These map blocks without either.
void* tryAllocateSOS2Block(size_t alignment, size_t size);
void freeSOS2Block(void*);

} // namespace JSC
