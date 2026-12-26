#pragma once
#include <WebCore/SWRegistrationStore.h>
#include <WebCore/SWServer.h>
#include <wtf/RunLoop.h>

namespace WebCore {
class LocalFrame;
class SubresourceLoader;
}

// What the parts of the page process's service workers call of each other: the
// server with its connections (service_workers.cpp), the registrations' files
// (service_worker_registrations.cpp) and the fetches that workers answer
// (service_worker_fetches.cpp).
namespace SOS2 {
// Made by installServiceWorkers, for the process's life.
extern WebCore::SWServer *swServer;
// Work that WebKit sends to another process as a message: it runs on a later
// turn of the page's event loop, in the order sent.
inline void later(Function<void()> &&work) { RunLoop::mainSingleton().dispatch(WTF::move(work)); }

// The connection that fetch events come from, as the workers know it.
WebCore::SWServerConnectionIdentifier connectionIdentifier();
// A navigation's, or a worker script's, request: the registration whose
// scope it falls in controls the client it makes, as WebKit's
// WebSWServerConnection::controlClient has it.
RefPtr<WebCore::SWServerRegistration> controlClient(WebCore::SubresourceLoader &,
                                                    WebCore::LocalFrame &);
// The notifications of a registration that goes.
void dropNotifications(const URL &scope);

// The server's store: the registrations' files.
Ref<WebCore::SWRegistrationStore> makeRegistrationStore();
// The registrations of an origin already read that other processes have
// stored since: the server gets those it does not have.
void refreshRegistrations(const WebCore::SecurityOriginData &topOrigin);
// A worker's activate event has run: whoever reads its file from now on
// takes it for activated.
void workerActivated(const WebCore::SWServerWorker &);

// The worker's thread stopped. Its fetches that it ended told so before;
// those still here it dropped unanswered: they end as WebKit's
// ServiceWorkerFetchTask::contextClosed ends them, after what came before.
void abandonFetches(WebCore::ServiceWorkerIdentifier);
}
