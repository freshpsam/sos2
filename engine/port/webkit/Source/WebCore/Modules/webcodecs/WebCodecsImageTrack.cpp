#include "config.h"
#include "WebCodecsImageTrack.h"

#include "WebCodecsImageDecoder.h"

namespace WebCore {

WebCodecsImageTrack::WebCodecsImageTrack(WebCodecsImageDecoder& decoder)
    : m_decoder(decoder)
{
}

void WebCodecsImageTrack::update(bool animated, unsigned frameCount, float repetitionCount)
{
    m_animated = animated;
    m_frameCount = frameCount;
    m_repetitionCount = repetitionCount;
}

void WebCodecsImageTrack::setSelected(bool selected)
{
    if (RefPtr decoder = m_decoder.get())
        decoder->selectTrack(*this, selected);
}

} // namespace WebCore
