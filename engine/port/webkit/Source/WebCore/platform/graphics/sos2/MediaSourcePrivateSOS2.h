#pragma once

#include "MediaSourcePrivate.h"
#include <wtf/WeakPtr.h>

namespace WebCore {

class MediaPlayerPrivateSOS2;

class MediaSourcePrivateSOS2 final : public MediaSourcePrivate {
public:
    static Ref<MediaSourcePrivateSOS2> create(MediaPlayerPrivateSOS2&, MediaSourcePrivateClient&);
    ~MediaSourcePrivateSOS2();

    constexpr MediaPlatformType platformType() const final { return MediaPlatformType::SOS2; }
    RefPtr<MediaPlayerPrivateInterface> player() const final;
    void setPlayer(MediaPlayerPrivateInterface*) final;

private:
    MediaSourcePrivateSOS2(MediaPlayerPrivateSOS2&, MediaSourcePrivateClient&);

    AddStatus addSourceBuffer(const ContentType&, const MediaSourceConfiguration&, RefPtr<SourceBufferPrivate>&) final;
    void durationChanged(const MediaTime&) final;
    void notifyActiveSourceBuffersChanged() final;

    WeakPtr<MediaPlayerPrivateSOS2> m_player;
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_BEGIN(WebCore::MediaSourcePrivateSOS2)
static bool isType(const WebCore::MediaSourcePrivate& mediaSource) { return mediaSource.platformType() == WebCore::MediaPlatformType::SOS2; }
SPECIALIZE_TYPE_TRAITS_END()
