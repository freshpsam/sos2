#include "config.h"
#include "NetworkStateNotifier.h"
#include <sos2.h>

namespace WebCore {
void NetworkStateNotifier::updateStateWithoutNotifying() {
    int flags = sos2_net_status(0, nullptr);
    m_isOnLine = flags > 0 && (flags & USER_NET_ADDRESS);
}

void NetworkStateNotifier::startObserving() {
    static auto *timer = new Timer([this] { updateState(); });
    timer->startRepeating(1_s);
}
}
