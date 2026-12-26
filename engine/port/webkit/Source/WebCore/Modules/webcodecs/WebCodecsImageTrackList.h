#pragma once

#include "JSDOMPromiseDeferredForward.h"
#include "WebCodecsImageTrack.h"
#include <wtf/RefPtr.h>
#include <wtf/UniqueRef.h>
#include <wtf/Vector.h>

namespace WebCore {

class WebCodecsImageTrackList : public RefCounted<WebCodecsImageTrackList> {
public:
    static Ref<WebCodecsImageTrackList> create() { return adoptRef(*new WebCodecsImageTrackList); }
    ~WebCodecsImageTrackList();

    using ReadyPromise = DOMPromiseProxy<IDLUndefined>;
    ReadyPromise& ready() { return m_readyPromise.get(); }
    unsigned length() const { return m_tracks.size(); }
    RefPtr<WebCodecsImageTrack> item(unsigned index) const { return index < m_tracks.size() ? m_tracks[index].ptr() : nullptr; }
    bool isSupportedPropertyIndex(unsigned index) const { return index < m_tracks.size(); }
    int selectedIndex() const { return m_selectedIndex; }
    RefPtr<WebCodecsImageTrack> selectedTrack() const { return m_selectedIndex < 0 ? nullptr : item(m_selectedIndex); }

    void append(Ref<WebCodecsImageTrack>&& track) { m_tracks.append(WTF::move(track)); }
    // Selects the given track, or none.
    void select(WebCodecsImageTrack*);
    void clear();

private:
    WebCodecsImageTrackList();

    const UniqueRef<ReadyPromise> m_readyPromise;
    Vector<Ref<WebCodecsImageTrack>> m_tracks;
    int m_selectedIndex { -1 };
};

} // namespace WebCore
