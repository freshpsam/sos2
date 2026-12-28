#pragma once

#include <wtf/Ref.h>
#include <wtf/RefCounted.h>
#include <wtf/WeakPtr.h>

namespace WebCore {

class WebCodecsImageDecoder;

class WebCodecsImageTrack : public RefCounted<WebCodecsImageTrack> {
public:
    static Ref<WebCodecsImageTrack> create(WebCodecsImageDecoder& decoder) { return adoptRef(*new WebCodecsImageTrack(decoder)); }

    bool animated() const { return m_animated; }
    unsigned frameCount() const { return m_frameCount; }
    float repetitionCount() const { return m_repetitionCount; }
    bool selected() const { return m_selected; }
    void setSelected(bool);

    // What the data so far says of the image.
    void update(bool animated, unsigned frameCount, float repetitionCount);
    void setSelectedFlag(bool selected) { m_selected = selected; }

private:
    explicit WebCodecsImageTrack(WebCodecsImageDecoder&);

    WeakPtr<WebCodecsImageDecoder> m_decoder;
    bool m_animated { false };
    unsigned m_frameCount { 0 };
    float m_repetitionCount { 0 };
    bool m_selected { false };
};

} // namespace WebCore
