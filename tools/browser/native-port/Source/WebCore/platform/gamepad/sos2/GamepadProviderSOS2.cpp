#include "config.h"
#include "GamepadProviderSOS2.h"

#if ENABLE(GAMEPAD)

#include "GamepadProvider.h"
#include "GamepadProviderClient.h"
#include "PlatformGamepad.h"
#include "SharedGamepadValue.h"
#include <array>
#include <cstring>
#include <sos2/system.h>
#include <wtf/HexNumber.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/MakeString.h>

namespace WebCore {

namespace {

// Pads are read as often as an Xbox 360 pad reports while some are on
// screen, and otherwise often enough to see one come or the page shown.
constexpr Seconds activeInterval { 8_ms };
constexpr Seconds idleInterval { 250_ms };

// A button pressed or an axis past half its travel is a user's gesture, as
// Chrome takes it: only after one do pads already there when a page began
// to listen show themselves to it.
constexpr double gestureAxis = 0.5;

double fraction(int value)
{
    return std::clamp(value / double(USER_GAMEPAD_VALUE_MAX), -1.0, 1.0);
}

// A pad in a slot of the kernel's, whose index is the slot's. Its controls'
// count never changes: another pad in the slot is another GamepadSOS2.
class GamepadSOS2 final : public PlatformGamepad {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(GamepadSOS2);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(GamepadSOS2);
public:
    GamepadSOS2(unsigned index, const user_gamepad& pad)
        : PlatformGamepad(index)
        , m_pad(pad)
        , m_axes(std::min<size_t>(pad.axis_count, USER_GAMEPAD_AXIS_MAX))
        , m_buttons(std::min<size_t>(pad.button_count, USER_GAMEPAD_BUTTON_MAX))
    {
        // The id as Chrome makes it, which pages and their libraries parse.
        bool standard = pad.flags & USER_GAMEPAD_STANDARD;
        auto name = String::fromUTF8(std::span<const char> { pad.name, strnlen(pad.name, sizeof(pad.name)) });
        m_id = makeString(name.isEmpty() ? "USB gamepad"_s : name, " ("_s, standard ? "STANDARD GAMEPAD "_s : ""_s,
            "Vendor: "_s, hex(pad.vendor, 4, Lowercase), " Product: "_s, hex(pad.product, 4, Lowercase), ')');
        m_mapping = standard ? "standard"_s : emptyString();
        m_connectTime = MonotonicTime::now();
        update(pad);
    }

    const Vector<SharedGamepadValue>& axisValues() const final { return m_axes; }
    const Vector<SharedGamepadValue>& buttonValues() const final { return m_buttons; }

    bool isSameDevice(const user_gamepad& pad) const
    {
        return pad.vendor == m_pad.vendor && pad.product == m_pad.product && pad.flags == m_pad.flags
            && pad.axis_count == m_pad.axis_count && pad.button_count == m_pad.button_count
            && std::ranges::equal(pad.name, m_pad.name);
    }

    // The kernel's values taken, and whether they are a gesture.
    bool update(const user_gamepad& pad)
    {
        m_pad = pad;
        m_lastUpdateTime = MonotonicTime::fromRawSeconds(pad.changed_us / 1e6);
        bool gesture = pad.pressed;
        for (size_t i = 0; i < m_axes.size(); ++i) {
            m_axes[i].setValue(fraction(std::span { pad.axes }[i]));
            gesture |= std::abs(m_axes[i].value()) > gestureAxis;
        }
        for (size_t i = 0; i < m_buttons.size(); ++i)
            m_buttons[i].setValue(fraction(std::span { pad.buttons }[i]));
        return gesture;
    }

private:
    user_gamepad m_pad;
    Vector<SharedGamepadValue> m_axes;
    Vector<SharedGamepadValue> m_buttons;
};

class GamepadProviderSOS2 final : public GamepadProvider {
public:
    GamepadProviderSOS2()
        : m_timer(RunLoop::mainSingleton(), "GamepadProviderSOS2::Timer"_s, [this] { poll(); })
        , m_platformGamepads(USER_GAMEPAD_MAX)
    {
    }

private:
    void startMonitoringGamepads(GamepadProviderClient& client) final
    {
        bool first = m_clients.isEmptyIgnoringNullReferences();
        m_clients.add(client);
        if (!first)
            return;
        m_initial = true;
        m_timer.startOneShot(0_s);
    }

    // The pads are kept, and a client that comes later finds them as pads that
    // were there before it. Destroying them here could pull one from under a
    // client that stops in the middle of an event about it.
    void stopMonitoringGamepads(GamepadProviderClient& client) final
    {
        if (m_clients.remove(client) && m_clients.isEmptyIgnoringNullReferences())
            m_timer.stop();
    }

    // Always one entry for each slot, so that the navigators' lists, which
    // take this one's length, have each pad's index.
    const Vector<WeakPtr<PlatformGamepad>>& platformGamepads() final { return m_platformGamepads; }

    // Rumble would need interrupt OUT transfers, which the kernel makes none of.
    void playEffect(unsigned, const String&, GamepadHapticEffectType, const GamepadEffectParameters&, CompletionHandler<void(bool)>&& completionHandler) final { completionHandler(false); }
    void stopEffects(unsigned, const String&, CompletionHandler<void()>&& completionHandler) final { completionHandler(); }

    void poll();

    RunLoop::Timer m_timer;
    Vector<WeakPtr<PlatformGamepad>> m_platformGamepads;
    std::array<std::unique_ptr<GamepadSOS2>, USER_GAMEPAD_MAX> m_gamepads;
    // Until the pads are first read on screen: those found then were there
    // before the client, which learns of them only with a gesture
    // (EventMakesGamepadsVisible::No, as GamepadProviderLibWPE does).
    bool m_initial { true };
};

void GamepadProviderSOS2::poll()
{
    // Off screen the kernel reads no slot, and every pad is left as it was.
    std::array<user_gamepad, USER_GAMEPAD_MAX> pads { };
    unsigned count = std::min<unsigned>(std::max(sos2_gamepad_read(pads.data(), pads.size()), 0), pads.size());
    auto visibility = m_initial ? EventMakesGamepadsVisible::No : EventMakesGamepadsVisible::Yes;
    bool active = false, gesture = false;
    for (unsigned i = 0; i < count; ++i) {
        auto& pad = pads[i];
        bool connected = pad.flags & USER_GAMEPAD_CONNECTED;
        if (m_gamepads[i] && (!connected || !m_gamepads[i]->isSameDevice(pad))) {
            auto gone = std::exchange(m_gamepads[i], nullptr);
            m_platformGamepads[i] = nullptr;
            Vector<Ref<GamepadProviderClient>> clients;
            for (Ref client : m_clients)
                clients.append(WTF::move(client));
            for (auto& client : clients)
                client->platformGamepadDisconnected(*gone);
        }
        if (!connected)
            continue;
        active = true;
        if (!m_gamepads[i]) {
            m_gamepads[i] = makeUnique<GamepadSOS2>(i, pad);
            m_platformGamepads[i] = m_gamepads[i].get();
            Vector<Ref<GamepadProviderClient>> clients;
            for (Ref client : m_clients)
                clients.append(WTF::move(client));
            for (auto& client : clients)
                client->platformGamepadConnected(*m_gamepads[i], visibility);
        } else
            gesture |= m_gamepads[i]->update(pad);
    }
    if (gesture && !m_initial) {
        setShouldMakeGamepadsVisibile();
        dispatchPlatformGamepadInputActivity();
    }
    if (count)
        m_initial = false;
    if (!m_clients.isEmptyIgnoringNullReferences())
        m_timer.startOneShot(active ? activeInterval : idleInterval);
}

} // namespace

void installGamepadProviderSOS2()
{
    static NeverDestroyed<GamepadProviderSOS2> provider;
    GamepadProvider::setSharedProvider(provider);
}

} // namespace WebCore

#endif // ENABLE(GAMEPAD)
