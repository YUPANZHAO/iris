#include "core/media_session.h"
#include "graph/endpoint_av_graph.h"
#include "sdp/sdp.h"
#include "tools/callback_port.h"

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

Status connectTracks(EndpointAVGraph& graph, const sdp::SdpNegotiationResult& result,
                     const sdp::SdpSessionDescription& remote) {
    if (!result.status.ok) return result.status;
    bool accepted = false;
    // The negotiator preserves remote m-line order, including rejected sections.
    for (size_t i = 0; i < result.description.media.size(); ++i) {
        const auto& section = result.description.media[i];
        if (section.rejected) continue;
        EndpointAVGraph::TrackConfig track;
        track.direction = section.direction;
        if (track.direction != MediaDirection::Inactive) {
            if (section.codecs.empty()) return Status::failure("missing negotiated codec");
            track.format = section.codecs.front();
            const auto& transport = remote.media.at(i).transport;
            if (transport.protocol != "RTP/AVP" && transport.protocol != "RTP/AVPF")
                return Status::failure("unsupported RTP profile");
            const auto address = transport.attributes.find("connectionAddress");
            const auto& host = address == transport.attributes.end()
                ? remote.connection.address : address->second;
            // We advertise separate ports, including when the peer offers optional mux.
            const auto rtcp = transport.controlPort
                ? transport.controlPort : static_cast<uint16_t>(transport.dataPort + 1);
            track.remote = {{host, transport.dataPort}, {host, rtcp}};
        }
        auto status = graph.Connect(section.kind, track);
        if (!status.ok) return status;
        accepted = true;
    }
    return accepted ? Status{} : Status::failure("no compatible media");
}

MediaPortPtr videoSink(CallId id, MediaSession::VideoCallbackProvider provider,
                       VideoFrameKind kind) {
    return std::make_shared<CallbackPort>([id = std::move(id), provider = std::move(provider), kind]
                                         (MediaPacketPtr packet) {
        auto callback = provider ? provider() : VideoFrameCallback{};
        if (callback) callback(id, kind, *packet);
    });
}

} // namespace

struct MediaSession::Impl {
    CallId id;
    std::string uri;
    MediaRuntimeConfig config;
    MediaPortPtr audio, video, preview;
    uint64_t version = 0;
    bool active = false;
    bool muted = false;
    bool videoStopped = false;

    struct Negotiation {
        std::unique_ptr<EndpointAVGraph> graph;
        sdp::SdpSessionDescription local;
        std::string remoteOffer;
    };
    Negotiation pending;
    std::unique_ptr<EndpointAVGraph> graph;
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
        EndpointAVGraph::Config endpoint;
        endpoint.audio_input = config.audioInput;
        endpoint.video_input = config.videoInput;
        endpoint.placeholder_label = uri;
        endpoint.audio_bitrate_kbps = config.audioBitrateKbps;
        endpoint.video_bitrate_kbps = config.videoBitrateKbps;
        endpoint.video_width = config.videoWidth;
        endpoint.video_height = config.videoHeight;
        endpoint.video_fps = config.videoFps;
        next.graph = std::make_unique<EndpointAVGraph>(std::move(endpoint));
        next.graph->port("audio")->Link(audio);
        next.graph->port("video")->Link(video);
        next.graph->port("preview")->Link(preview);
        for (auto kind : {MediaKind::AUDIO, MediaKind::VIDEO}) {
            const bool isAudio = kind == MediaKind::AUDIO;
            if (!(isAudio ? config.audioEnabled : config.videoEnabled)) continue;
            sdp::SdpMediaDescription section;
            section.kind = kind;
            section.mid = to_string(kind);
            section.direction = isAudio ? audioDirection : videoDirection;
            auto status = addCodec(config, section);
            if (!status.ok) return status;
            EndpointAVGraph::Endpoints bound;
            status = next.graph->Bind(kind, bound);
            if (!status.ok) return status;
            section.transport.dataPort = bound.rtp.port;
            section.transport.controlPort = bound.rtcp.port;
            local.media.push_back(std::move(section));
        }
        sdp::SdpNegotiationResult result;
        if (offer) {
            sdp::SdpSessionDescription remote;
            auto status = sdp::SdpParser{}.parse(*offer, &remote);
            if (!status.ok) return status;
            result = sdp::SdpNegotiator{}.createAnswer(local, remote);
            status = connectTracks(*next.graph, result, remote);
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
        if (muted) pending.graph->SetSending(MediaKind::AUDIO, false);
        if (videoStopped) pending.graph->SetSending(MediaKind::VIDEO, false);
        if (active) {
            graph->Suspend();
            auto status = pending.graph->Start();
            if (!status.ok) {
                active = graph->Start().ok;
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
    : impl_(new Impl{std::move(callId), std::move(localUri), std::move(runtime)}) {
    impl_->audio = std::make_shared<CallbackPort>(
        [id = impl_->id, provider = std::move(audio)](MediaPacketPtr packet) {
            auto callback = provider ? provider() : AudioFrameCallback{};
            if (callback) callback(id, *packet);
        });
    impl_->video = videoSink(impl_->id, video, VideoFrameKind::Remote);
    impl_->preview = videoSink(impl_->id, std::move(video), VideoFrameKind::LocalPreview);
}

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
    status = connectTracks(*pending.graph, result, remote);
    if (!status.ok) return status;
    status = impl_->commit();
    if (status.ok) impl_->lastAnswer = answer;
    return status;
}

Status MediaSession::start() {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    auto status = impl_->graph->Start();
    impl_->active = status.ok;
    return status;
}

Status MediaSession::suspend() {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    impl_->graph->Suspend();
    impl_->active = false;
    return {};
}

void MediaSession::stop() noexcept {
    if (impl_->graph) {
        impl_->graph->Suspend();
        impl_->finalStats = stats();
        impl_->graph.reset();
    }
    impl_->pending = {};
    impl_->active = false;
}

Status MediaSession::setMuted(MediaKind kind, bool muted) {
    if (!impl_->graph) return Status::failure("media session is not negotiated");
    auto result = impl_->graph->SetSending(kind, !muted);
    if (result.ok) {
        if (kind == MediaKind::AUDIO) impl_->muted = muted;
        else impl_->videoStopped = muted;
    }
    return result;
}

MediaStats MediaSession::stats() const {
    if (!impl_->graph) return impl_->finalStats;
    const auto snapshot = impl_->graph->GetStats();
    MediaStats stats;
    stats.packetsSent = snapshot.packets_sent;
    stats.bytesSent = snapshot.bytes_sent;
    stats.sendErrors = snapshot.send_errors;
    stats.packetsReceived = snapshot.packets_received;
    stats.bytesReceived = snapshot.bytes_received;
    stats.audioFramesDecoded = snapshot.audio_frames_decoded;
    stats.videoFramesDecoded = snapshot.video_frames_decoded;
    return stats;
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
