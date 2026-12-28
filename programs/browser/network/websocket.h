#pragma once

#include <wtf/Forward.h>

namespace WebCore {
class Document;
class ThreadableWebSocketChannel;
class WebSocketChannelClient;
}

namespace SOS2 {
// A WebSocket's channel (RFC 6455) for a document, which WebCore's bridge
// (WorkerThreadableWebSocketChannel) also gives its workers' sockets: the
// socket provider's channel in every page.
RefPtr<WebCore::ThreadableWebSocketChannel>
createWebSocketChannel(WebCore::Document &, WebCore::WebSocketChannelClient &);
}
