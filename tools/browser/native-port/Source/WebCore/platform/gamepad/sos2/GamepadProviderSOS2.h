#pragma once

#if ENABLE(GAMEPAD)

namespace WebCore {

// The Gamepad API on SOS2: the USB gamepads the kernel keeps for the program
// on screen (SYS_GAMEPAD_READ), read on the main thread while a page uses
// them. The browser installs the provider at start.
void installGamepadProviderSOS2();

} // namespace WebCore

#endif // ENABLE(GAMEPAD)
