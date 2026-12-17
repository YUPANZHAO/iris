#include "core/media_session.h"
#include "core/sip_media_graph.h"

#include <utility>

namespace iris::core {
namespace sdp = media::sdp;
using media::Status;

namespace {

Status addCodec(const MediaRuntimeConfig& config, sdp::SdpMediaDescription& section) {
    const bool audio = section.kind == MediaKind::AUDIO;
    auto format = audio
        ? RtpPayloadFormat{AudioCodec::Opus, 111, 48000, 2}
        : RtpPayloadFormat{VideoCodec::H264, 96, 90000, 0, "packetization-mode=1"};
    bool specified = false;
    for (const auto& preference : config.codecPreferences) {
        if (std::holds_alternative<AudioCodec>(preference.codec) != audio) continue;
        specified = true;
        if (preference.codec != format.codec ||
            (preference.clock_rate && preference.clock_rate != format.clock_rate) ||
            (preference.channels && preference.channels != format.channels)) continue;
        if (preference.payload_type >= 0) format.payload_type = preference.payload_type;
        if (!preference.fmtp.empty()) format.fmtp = preference.fmtp;
        section.codecs.push_back(std::move(format));
        return {};
    }
    if (specified) return Status::failure("unsupported media codec preference");
    section.codecs.push_back(std::move(format));
    return {};
}

} // namespace

struct MediaSession::Impl {
    CallId id;
    std::string uri;
    MediaRuntimeConfig config;
    AudioCallbackProvider audio;
    VideoCallbackProvider video;
    uint64_t version = 0;
    bool active = false;
    bool muted = false;
    bool videoStopped = false;

    struct Negotiation {
        std::unique_ptr<SipMediaGraph> graph;
        sdp::SdpSessionDescription local;
        std::string remoteOffer;
    };
    Negotiation pending;
    std::unique_ptr<SipMediaGraph> graph;
    std::string lastAnswer;
    MediaStats finalStats;

    Status prepare(MediaDirection audioDirection, MediaDirection videoDirection,
                   const std::string* offer, std::string* text) {
        if (!text) return Status::failure("SDP output is null");
        Negotiation next;
        auto& local = next.local;
        local.origin.username = "iris";
        local.origin.sessionId = std::hash<std::string>{}(id.value);
        local.origin.sessionVersion = ++version;
        local.connection.address = config.mediaAddress.empty() || config.mediaAddress == "auto"
            ? "127.0.0.1" : config.mediaAddress;
        local.origin.unicastAddress = local.connection.address;
        next.graph = std::make_unique<SipMediaGraph>(id, uri, config, audio, video);
        for (auto kind : {MediaKind::AUDIO, MediaKind::VIDEO}) {
            const bool isAudio = kind == MediaKind::AUDIO;
            if (!(isAudio ? config.audioEnabled : config.videoEnabled)) continue;
            sdp::SdpMediaDescription section;
            section.kind = kind;
            section.mid = to_string(kind);
            section.direction = isAudio ? audioDirection : videoDirection;
            auto status = addCodec(config, section);
            if (!status.ok) return status;
            status = next.graph->bind(section);
            if (!status.ok) return status;
            local.media.push_back(std::move(section));
        }
        sdp::SdpNegotiationResult result;
        if (offer) {
            sdp::SdpSessionDescription remote;
            auto status = sdp::SdpParser{}.parse(*offer, &remote);
            if (!status.ok) return status;
            result = sdp::SdpNegotiator{}.createAnswer(local, remote);
            status = next.graph->connect(result, remote);
            if (!status.ok) return status;
            next.remoteOffer = *offer;
        } else {
            result = sdp::SdpNegotiator{}.createOffer(local);
        }
        if (!result.status.ok) return result.status;
        auto status = sdp::SdpBuilder{}.build(result.description, text);
        if (status.ok) pending = std::move(next);
        return status;
    }

    Status commit() {
        // Keep the current call running until the new descriptions and ports
        // are valid. Release exclusive capture devices before opening them again.
        if (muted) pending.graph->setAudioMuted(true);
        if (videoStopped) pending.graph->setVideoStopped(true);
        if (active) {
            graph->suspend();
            auto status = pending.graph->start();
            if (!status.ok) {
                active = graph->start().ok;
                return status;
            }
        }
        graph = std::move(pending.graph);
        pending = {};
        lastAnswer.clear();
        return {};
    }
};

MediaSession::MediaSession(CallId callId, std::string localUri, MediaRuntimeConfig runtime,
                           AudioCallbackProvider audio, VideoCallbackProvider video)
    : impl_(new Impl{std::move(callId), std::move(localUri), std::move(runtime),
                     std::move(audio), std::move(video)}) {}

MediaSession::~MediaSession() = default;

Status MediaSession::prepareOutgoing(std::string* text) {
    return impl_->prepare(MediaDirection::SendRecv, MediaDirection::SendRecv, nullptr, text);
}

Status MediaSession::prepareAnswer(const std::string& offer, std::string* text) {
    auto status = createReinviteAnswer(offer, text);
    return status.ok ? impl_->commit() : status;
}

Status MediaSession::applyRemoteAnswer(const std::string& answer) {
    auto& pending = impl_->pending;
    if (!pending.graph || !pending.remoteOffer.empty()) {
        if (impl_->graph && !answer.empty() && answer == impl_->lastAnswer) return {};
        return Status::failure("no pending local offer");
    }
    sdp::SdpSessionDescription remote;
    auto status = sdp::SdpParser{}.parse(answer, &remote);
    if (!status.ok) return status;
    auto result = sdp::SdpNegotiator{}.applyRemoteAnswer(pending.local, remote);
    status = pending.graph->connect(result, remote);
    if (!status.ok) return status;
    status = impl_->commit();
    if (status.ok) impl_->lastAnswer = answer;
    return status;
}

Status MediaSession::start() {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    auto status = impl_->graph->start();
    impl_->active = status.ok;
    return status;
}

Status MediaSession::suspend() {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    impl_->graph->suspend();
    impl_->active = false;
    return {};
}

void MediaSession::stop() noexcept {
    if (impl_->graph) {
        impl_->graph->suspend();
        impl_->finalStats = impl_->graph->stats();
        impl_->graph.reset();
    }
    impl_->pending = {};
    impl_->active = false;
}

Status MediaSession::setMuted(MediaKind kind, bool muted) {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    if (kind == MediaKind::AUDIO) {
        auto result = impl_->graph->setAudioMuted(muted);
        if (result.ok) impl_->muted = muted;
        return result;
    }
    if (kind == MediaKind::VIDEO) {
        auto result = impl_->graph->setVideoStopped(muted);
        if (result.ok) impl_->videoStopped = muted;
        return result;
    }
    return Status::failure("unknown media kind");
}

MediaStats MediaSession::stats() const {
    return impl_->graph ? impl_->graph->stats() : impl_->finalStats;
}

Status MediaSession::createReinviteOffer(MediaDirection audioDirection,
                                         MediaDirection videoDirection, std::string* text) {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    return impl_->prepare(audioDirection, videoDirection, nullptr, text);
}

Status MediaSession::createReinviteAnswer(const std::string& offer, std::string* text) {
    return impl_->prepare(MediaDirection::SendRecv, MediaDirection::SendRecv, &offer, text);
}

Status MediaSession::applyIncomingOffer(const std::string& offer) {
    if (!impl_->pending.graph || impl_->pending.remoteOffer != offer || offer.empty())
        return Status::failure("no matching pending remote offer");
    return impl_->commit();
}

} // namespace iris::core
