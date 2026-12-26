#include "config.h"
#include "SharedMemory.h"

namespace WebCore {

// Shared memory carries data between WebKit's processes, and SOS2's page is
// the only one: nothing asks for any.
RefPtr<SharedMemory> SharedMemory::allocate(size_t) { return nullptr; }

SharedMemory::~SharedMemory() = default;

RefPtr<SharedMemory> SharedMemory::map(Handle&&, Protection, CopyOnWrite) { return nullptr; }

std::optional<SharedMemory::Handle> SharedMemory::createHandle(Protection) { return std::nullopt; }

} // namespace WebCore
