#pragma once

#include "core/media_session.h"
#include "media_graph.h"
#include "sdp/sdp.h"
#include "transport/io_transport_graph.h"

#include <atomic>
#include <thread>

namespace iris::core {

// One instance per SDP generation. The SIP dispatcher serializes lifecycle
// changes. Media threads only access ports and the shared callback state.
class SipMediaGraph final : public MediaGraph {
public:
    SipMediaGraph(CallId id, std::string uri, MediaRuntimeConfig config,
                  MediaSession::AudioCallbackProvider audio,
                  MediaSession::VideoCallbackProvider video);
    ~SipMediaGraph() override;

    media::Status bind(media::sdp::SdpMediaDescription& capability);
    media::Status connect(const media::sdp::SdpNegotiationResult& negotiated,
                          const media::sdp::SdpSessionDescription& remote);
    media::Status start();
    void suspend() noexcept;
    media::Status setAudioMuted(bool muted);
    media::Status setVideoStopped(bool stopped);
    MediaStats stats() const;

private:
    struct Output;
    struct Track;

    std::shared_ptr<Output> output_;
    std::shared_ptr<IOTransportGraph> io_;
    std::vector<std::shared_ptr<Track>> tracks_;
    std::atomic<bool> running_{false};
    std::thread timer_;
    media::Status setSending(MediaKind kind, bool enabled);
};

} // namespace iris::core
