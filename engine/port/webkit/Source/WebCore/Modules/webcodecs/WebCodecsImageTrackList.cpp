#include "config.h"
#include "WebCodecsImageTrackList.h"

#include "DOMPromiseProxy.h"

namespace WebCore {

WebCodecsImageTrackList::WebCodecsImageTrackList()
    : m_readyPromise(makeUniqueRef<ReadyPromise>())
{
}

WebCodecsImageTrackList::~WebCodecsImageTrackList() = default;

void WebCodecsImageTrackList::select(WebCodecsImageTrack* selectedTrack)
{
    m_selectedIndex = -1;
    for (size_t index = 0; index < m_tracks.size(); ++index) {
        bool selected = m_tracks[index].ptr() == selectedTrack;
        m_tracks[index]->setSelectedFlag(selected);
        if (selected)
            m_selectedIndex = static_cast<int>(index);
    }
}

void WebCodecsImageTrackList::clear()
{
    m_tracks.clear();
    m_selectedIndex = -1;
}

} // namespace WebCore
