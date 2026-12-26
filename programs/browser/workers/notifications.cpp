#include "config.h"
#include "notifications.h"
#include "browser/desktop.h"
#include "browser/storage/files.h"
#include "browser/panels/dialogs.h"
#include "service_workers.h"
#include <WebCore/ClientOrigin.h>
#include <WebCore/Document.h>
#include <WebCore/Notification.h>
#include <WebCore/NotificationClient.h>
#include <WebCore/NotificationData.h>
#include <WebCore/NotificationResources.h>
#include <WebCore/PermissionController.h>
#include <WebCore/PermissionName.h>
#include <WebCore/PermissionObserver.h>
#include <WebCore/PermissionState.h>
#include <WebCore/ScriptExecutionContext.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/SecurityOriginData.h>
#include <wtf/FileSystem.h>
#include <wtf/HashMap.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/WeakHashSet.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <errno.h>
#include <sos2/system.h>
#include <time.h>

namespace SOS2 {
using namespace WebCore;

namespace {
constexpr auto decisionsPath = "/data/notifications"_s;
// How long the desktop shows a notice, about.
constexpr Seconds noticeTime = 5_s;

// Each origin's decision: whether it may show notifications.
using Decisions = HashMap<String, bool>;

Decisions readDecisions() {
    Decisions decisions;
    auto file = FileSystem::readEntireFile(decisionsPath);
    if (!file) return decisions;
    for (auto line : StringView(String::fromUTF8(file->span())).split('\n')) {
        if (line.startsWith("allow "_s)) decisions.set(line.substring(6).toString(), true);
        else if (line.startsWith("block "_s)) decisions.set(line.substring(6).toString(), false);
    }
    return decisions;
}

// A reader finds the old decisions or the new (replaceFile).
void writeDecisions(const Decisions &decisions) {
    StringBuilder text;
    for (auto &decision : decisions)
        text.append(decision.value ? "allow "_s : "block "_s, decision.key, '\n');
    replaceFile(decisionsPath.characters(), asBytes(text.toString().utf8().span()));
}

Decisions decisions;
MonotonicTime decisionsRead;

// What was decided for an origin, as another page's process may have
// decided it up to a second ago.
std::optional<bool> decision(const SecurityOriginData &origin) {
    if (origin.isOpaque()) return std::nullopt;
    auto now = MonotonicTime::now();
    if (now - decisionsRead >= 1_s) {
        decisions = readDecisions();
        decisionsRead = now;
    }
    auto found = decisions.find(origin.toString());
    return found == decisions.end() ? std::nullopt : std::optional(found->value);
}

PermissionState permissionState(const SecurityOriginData &origin) {
    auto allowed = decision(origin);
    return !allowed ? PermissionState::Prompt
                    : *allowed ? PermissionState::Granted : PermissionState::Denied;
}

NotificationPermission notificationPermission(std::optional<bool> allowed) {
    return !allowed ? NotificationPermission::Default
                    : *allowed ? NotificationPermission::Granted : NotificationPermission::Denied;
}

class Permissions final : public PermissionController {
public:
    void query(ClientOrigin &&origin, PermissionDescriptor descriptor, const WeakPtr<Page> &,
               PermissionQuerySource,
               CompletionHandler<void(std::optional<PermissionState>)> &&completion) final {
        completion(descriptor.name == PermissionName::Notifications
                       ? permissionState(origin.clientOrigin)
                       : PermissionState::Prompt);
    }

    void addObserver(PermissionObserver &observer) final { m_observers.add(observer); }

    void removeObserver(PermissionObserver &observer) final { m_observers.remove(observer); }

    void storageAccessPermissionChanged(const RegistrableDomain &,
                                        const RegistrableDomain &) final { }

    void permissionChanged(PermissionName, const SecurityOriginData &) final { }

    void addChangeListener(PermissionName, const RegistrableDomain &,
                           const RegistrableDomain &) final { }

    void removeChangeListener(PermissionName, const RegistrableDomain &,
                              const RegistrableDomain &) final { }

    // The origin's notifications were decided in this process.
    void decided(const SecurityOriginData &origin) {
        auto state = permissionState(origin);
        Vector<WeakPtr<PermissionObserver>> changed;
        for (auto &observer : m_observers)
            if (observer.descriptor().name == PermissionName::Notifications &&
                observer.origin().clientOrigin == origin && observer.currentState() != state)
                changed.append(observer);
        for (auto &observer : changed)
            if (observer) observer->stateChanged(state);
    }

private:
    WeakHashSet<PermissionObserver> m_observers;
};

Permissions &permissions() {
    static auto &controller = adoptRef(*new Permissions).leakRef();
    return controller;
}

void decide(const SecurityOriginData &origin, bool allowed) {
    bool locked = false;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        int rc = sos2_path_lock(decisionsPath.characters(), 1);
        if (!rc) {
            locked = true;
            break;
        }
        if (rc != -EBUSY) break;
        struct timespec pause = {0, 2000000};
        nanosleep(&pause, nullptr);
    }
    // Read again under lock: another page may have decided for another origin.
    decisions = readDecisions();
    decisions.set(origin.toString(), allowed);
    decisionsRead = MonotonicTime::now();
    writeDecisions(decisions);
    if (locked) sos2_path_lock(decisionsPath.characters(), 0);
    permissions().decided(origin);
}

// Whether the desktop took its notice: its title and body.
bool notice(const NotificationData &data) {
    return browserNotice(data.title.isEmpty() || data.body.isEmpty()
                             ? makeString(data.title, data.body)
                             : makeString(data.title, ": "_s, data.body));
}

// A registration's (showNotification()): listed whether the desktop took it
// or not.
void showPersistent(NotificationData &&data) {
    notice(data);
    serviceWorkerNotificationShown(WTF::move(data));
}

// One for every page of the process: notifications are the browser's.
class Notifications final : public NotificationClient {
public:
    bool show(ScriptExecutionContext &, NotificationData &&data, RefPtr<NotificationResources> &&,
              CompletionHandler<void()> &&shown) final {
        CompletionHandlerCallingScope scope(WTF::move(shown));
        if (data.isPersistent()) {
            showPersistent(WTF::move(data));
            return true;
        }
        bool posted = notice(data);
        if (!data.contextIdentifier) return posted;
        if (!posted) {
            Notification::ensureOnNotificationThread(data, [](Notification *notification) {
                if (notification) notification->dispatchErrorEvent();
            });
            return false;
        }
        Notification::ensureOnNotificationThread(data, [](Notification *notification) {
            if (notification) notification->dispatchShowEvent();
        });
        auto identifier = data.notificationID;
        m_shown.set(identifier, *data.contextIdentifier);
        RunLoop::mainSingleton().dispatchAfter(noticeTime,
                                               [this, identifier] { close(identifier); });
        return true;
    }

    void cancel(NotificationData &&data) final {
        if (data.isPersistent()) serviceWorkerNotificationClosed(data);
        else close(data.notificationID);
    }

    void notificationObjectDestroyed(NotificationData &&data) final {
        m_shown.remove(data.notificationID);
    }

    void notificationControllerDestroyed() final { }

    // WebCore has checked the page may ask (a secure context, its top
    // frame's origin, a tap): asked once, the answer stands.
    void requestPermission(ScriptExecutionContext &context, PermissionHandler &&answered) final {
        RefPtr origin = context.securityOrigin();
        if (!origin || origin->isOpaque()) return answered(NotificationPermission::Denied);
        auto data = origin->data();
        if (auto allowed = decision(data)) return answered(notificationPermission(allowed));
        auto label = data.toString();
        askPermission(dynamicDowncast<Document>(context),
                      makeString(label, " wants to show notifications."_s),
                      [data, answered = WTF::move(answered)](std::optional<bool> allowed) mutable {
                          if (allowed) decide(data, *allowed);
                          answered(notificationPermission(allowed));
                      });
    }

    Permission checkPermission(ScriptExecutionContext *context) final {
        RefPtr origin = context ? context->securityOrigin() : nullptr;
        return notificationPermission(origin ? decision(origin->data()) : std::nullopt);
    }

private:
    // Its close event, once.
    void close(const WTF::UUID &identifier) {
        auto context = m_shown.takeOptional(identifier);
        if (!context) return;
        Notification::ensureOnNotificationThread(
            *context, identifier, [](Notification *notification) {
                if (notification) notification->dispatchCloseEvent();
            });
    }

    // The notifications shown and not yet closed, and where each was made.
    HashMap<WTF::UUID, ScriptExecutionContextIdentifier> m_shown;
};

// A service worker's, called on its thread: the page's answers, from the main
// thread. Its notifications are its registration's.
class WorkerNotifications final : public NotificationClient {
public:
    bool show(ScriptExecutionContext &context, NotificationData &&data,
              RefPtr<NotificationResources> &&, CompletionHandler<void()> &&shown) final {
        auto callback = context.addNotificationCallback(WTF::move(shown));
        callOnMainThread([worker = context.identifier(), callback,
                          data = WTF::move(data).isolatedCopy()]() mutable {
            showPersistent(WTF::move(data));
            ScriptExecutionContext::postTaskTo(worker, [callback](auto &scope) {
                if (auto done = scope.takeNotificationCallback(callback)) done();
            });
        });
        return true;
    }

    void cancel(NotificationData &&data) final {
        callOnMainThread([data = WTF::move(data).isolatedCopy()] {
            serviceWorkerNotificationClosed(data);
        });
    }

    void notificationObjectDestroyed(NotificationData &&) final { }

    void notificationControllerDestroyed() final { }

    // Only a window asks.
    void requestPermission(ScriptExecutionContext &, PermissionHandler &&answered) final {
        answered(Permission::Default);
    }

    Permission checkPermission(ScriptExecutionContext *context) final {
        RefPtr origin = context ? context->securityOrigin() : nullptr;
        if (!origin) return Permission::Default;
        std::optional<bool> allowed;
        callOnMainThreadAndWait(
            [&allowed, origin = origin->data().isolatedCopy()] { allowed = decision(origin); });
        return notificationPermission(allowed);
    }
};
}

void provideNotifications(Page &page) {
    static auto *client = [] {
        // WebCore keeps a registration's notification open 30 s against
        // silent push, which SOS2 lacks: its script may close it at once.
        Notification::setOverridePersistentNotificationMinimumLifetime(0_s);
        return new Notifications;
    }();
    provideNotification(&page, client);
}

std::unique_ptr<NotificationClient> workerNotificationClient() {
    return std::make_unique<WorkerNotifications>();
}

Ref<PermissionController> permissionController() { return permissions(); }
}
