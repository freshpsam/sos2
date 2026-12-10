#include "config.h"
#include "AudioStreamSOS2.h"

#include <sos2.h>
#include <wtf/Lock.h>

namespace WebCore::AudioStreamSOS2 {

static Lock ownerLock;
static const void* owner WTF_GUARDED_BY_LOCK(ownerLock);

bool acquire(const void* newOwner, bool paused)
{
    Locker locker { ownerLock };
    if (owner || sos2_audio_pause(paused) < 0)
        return false;
    owner = newOwner;
    return true;
}

void release(const void* oldOwner)
{
    Locker locker { ownerLock };
    if (owner != oldOwner)
        return;
    sos2_audio_close();
    owner = nullptr;
}

} // namespace WebCore::AudioStreamSOS2
