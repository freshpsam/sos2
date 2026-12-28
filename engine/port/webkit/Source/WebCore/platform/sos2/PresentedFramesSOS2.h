#pragma once

namespace WebCore {

// The frames the page's process has presented, which the browser counts
// (programs/browser/view.cpp). By it a canvas tells that its page draws on it
// frame after frame (HTMLCanvasElement::noteRedraw). The main thread's.
inline unsigned presentedFramesSOS2 = 0;

} // namespace WebCore
