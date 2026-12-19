#include "core/sip_media_graph.h"
#include "callback_port.h"
#include "graph/rtp_engine_graph.h"
#include "nodes/codec/ffmpeg_audio_decode_node.h"
#include "nodes/codec/ffmpeg_audio_encode_node.h"
#include "nodes/codec/ffmpeg_video_decode_node.h"
#include "nodes/codec/ffmpeg_video_encode_node.h"
#include "nodes/source/ffmpeg_capture_node.h"
#include "nodes/source/placeholder_node.h"

#include <algorithm>
#include <chrono>
#include <random>

namespace iris::core {
namespace sdp = media::sdp;
using media::Status;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

Status resolveDevice(MediaKind kind, const std::string& input,
                     FFmpegCaptureNode::Config& capture) {
    if (input == "null" || input == "empty" || input == "none") return {};
    const bool audio = kind == MediaKind::AUDIO;
    auto& name = audio ? capture.audio_device : capture.video_device;
    if (input.rfind("lavfi:", 0) == 0 || input.rfind("dshow:", 0) == 0 ||
        (!audio && input.rfind("gdigrab:", 0) == 0)) {
        const auto split = input.find(':');
        capture.backend = input.substr(0, split);
        name = input.substr(split + 1);
        if (capture.backend == "dshow" && name.rfind(audio ? "audio=" : "video=", 0) == 0)
            name.erase(0, 6);
        return name.empty() ? Status::failure("empty capture device name") : Status{};
    }

    const auto devices = queryMediaDevices(kind).devices;
    const bool automatic = input.empty() || input == "auto";
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& device = devices[i];
        if (automatic ? device.isDefault :
            (input == device.id || input == device.name || input == std::to_string(i))) {
            capture.backend = device.backend.substr(device.backend.find('/') + 1);
            name = device.id;
            return {};
        }
    }
    return automatic ? Status{} : Status::failure("capture device was not found");
}

} // namespace

struct SipMediaGraph::Output {
    CallId id;
    std::string uri;
    MediaRuntimeConfig config;
    MediaSession::AudioCallbackProvider audio;
    MediaSession::VideoCallbackProvider video;
    std::atomic<bool> active{false};
    std::atomic<uint64_t> received{0}, bytes{0}, audioFrames{0}, videoFrames{0};

    void deliver(const MediaPacket& packet, bool preview) {
        if (!active) return;
        if (std::holds_alternative<AudioFrameParams>(packet.params)) {
            ++audioFrames;
            auto callback = audio ? audio() : AudioFrameCallback{};
            if (callback) callback(id, packet);
        } else if (std::holds_alternative<VideoFrameParams>(packet.params)) {
            if (!preview) ++videoFrames;
            auto callback = video ? video() : VideoFrameCallback{};
            if (callback) callback(id, preview ? VideoFrameKind::LocalPreview : VideoFrameKind::Remote,
                                   packet);
        }
    }
};

struct SipMediaGraph::Track final : MediaGraph {
    MediaKind kind;
    std::shared_ptr<Output> output;
    IOTransportGraph::UdpPorts data, control;
    std::shared_ptr<RtpEngineGraph> rtp = std::make_shared<RtpEngineGraph>();
    std::shared_ptr<FFmpegCaptureNode> capture;
    FFmpegCaptureNode::Config device;
    std::shared_ptr<FFmpegCodecNode> encoder;
    std::shared_ptr<PlaceholderNode> placeholder;
    RtpPayloadFormat format;
    bool connected = false;
    bool enabled = true;
    const Clock::time_point epoch = Clock::now();

    Track(MediaKind kind, std::shared_ptr<Output> output)
        : kind(kind), output(std::move(output)) { AddNode(rtp); }

    ~Track() override { stopCapture(); }

    MediaPortPtr adapter(CallbackPort::Handler handler) {
        auto port = std::make_shared<CallbackPort>(std::move(handler));
        AddPort(port);
        return port;
    }

    Status configure(const sdp::SdpMediaDescription& section) {
        const bool audio = kind == MediaKind::AUDIO;
        if (section.codecs.empty()) return Status::failure("missing negotiated codec");
        format = section.codecs.front();
        if (audio != std::holds_alternative<AudioCodec>(format.codec))
            return Status::failure("codec does not match media kind");
        const int pt = format.payload_type;
        const auto direction = section.direction;
        const bool send = direction == MediaDirection::SendRecv || direction == MediaDirection::SendOnly;
        const bool receive = direction == MediaDirection::SendRecv || direction == MediaDirection::RecvOnly;
        uint32_t ssrc = std::random_device{}();
        if (!ssrc) ssrc = 1;
        MediaPortPtr sendControl, receiveControl;
        if (send) {
            RtpEngineGraph::SendConfig config;
            config.ssrc = ssrc;
            config.payload_type = pt;
            config.clock_rate = format.clock_rate;
            auto tx = rtp->RequestSendPorts(config);
            if (!tx) return Status::failure("invalid RTP sender configuration");
            tx->rtp_out->Link(data.send_in);
            tx->rtcp_out->Link(control.send_in);
            sendControl = tx->rtcp_in;

            const auto& runtime = output->config;
            auto status = resolveDevice(kind, audio ? runtime.audioInput : runtime.videoInput, device);
            if (!status.ok) return status;
            if (!device.video_device.empty() && device.backend != "lavfi") {
                device.width = runtime.videoWidth;
                device.height = runtime.videoHeight;
                device.fps = runtime.videoFps;
            }
            if (!device.video_device.empty() || !device.audio_device.empty()) {
                capture = std::make_shared<FFmpegCaptureNode>();
                AddNode(capture);
            } else {
                placeholder = std::make_shared<PlaceholderNode>();
                AddNode(placeholder);
            }
            if (audio) encoder = std::make_shared<FFmpegAudioEncodeNode>();
            else encoder = std::make_shared<FFmpegVideoEncodeNode>();
            AddNode(encoder);
            encoder->port("out")->Link(tx->media_in);
            auto source = adapter([out = output, input = encoder->port("in"), audio, start = epoch]
                                  (MediaPacketPtr packet) {
                if (!out->active) return;
                // The device clock may restart on unmute. Keep one RTP timeline.
                auto pts = std::chrono::duration_cast<std::chrono::microseconds>(
                    Clock::now() - start).count();
                if (audio) std::get<AudioFrameParams>(packet->params).pts_us = pts;
                else {
                    std::get<VideoFrameParams>(packet->params).pts_us = pts;
                    try { out->deliver(*packet, true); } catch (...) {}
                }
                input->PushPacket(std::move(packet));
            });
            if (capture) capture->port(to_string(kind))->Link(source);
            else placeholder->port(to_string(kind))->Link(source);
        }

        if (receive) {
            std::shared_ptr<FFmpegCodecNode> decoder;
            int result;
            if (audio) {
                auto node = std::make_shared<FFmpegAudioDecodeNode>();
                result = node->Init({std::get<AudioCodec>(format.codec)});
                decoder = node;
            } else {
                auto node = std::make_shared<FFmpegVideoDecodeNode>();
                result = node->Init({std::get<VideoCodec>(format.codec)});
                decoder = node;
            }
            if (result < 0) return Status::failure("cannot initialize decoder", result);
            if (!rtp->RegisterPayloadType(format)) return Status::failure("invalid RTP format");
            AddNode(decoder);
            RtpEngineGraph::ReceiveConfig config;
            config.payload_type = pt;
            config.clock_rate = format.clock_rate;
            config.local_ssrc = ssrc;
            config.learn_ssrc = true;
            auto rx = rtp->RequestReceivePorts(config);
            if (!rx) return Status::failure("invalid RTP receiver configuration");
            receiveControl = rx->rtcp_in;
            rx->rtcp_out->Link(control.send_in);
            rx->media_out->Link(decoder->port("in"));
            decoder->port("out")->Link(adapter([out = output](MediaPacketPtr packet) {
                out->deliver(*packet, false);
            }));
            data.receive_out->Link(adapter([out = output, input = rx->rtp_in](MediaPacketPtr packet) {
                if (!out->active) return;
                ++out->received;
                out->bytes += packet->payload->size();
                input->PushPacket(std::move(packet));
            }));
        }
        control.receive_out->Link(adapter([sendControl, receiveControl, out = output]
                                          (MediaPacketPtr packet) {
            if (!out->active) return;
            if (sendControl) sendControl->PushPacket(packet);
            if (receiveControl) receiveControl->PushPacket(std::move(packet));
        }));
        connected = true;
        return {};
    }

    Status startCapture() {
        if (!encoder || !enabled || encoder->running()) return {};
        const auto& cfg = output->config;
        const bool audio = kind == MediaKind::AUDIO;
        if (audio && (cfg.audioBitrateKbps < 6 || cfg.audioBitrateKbps > 510))
            return Status::failure("invalid Opus bitrate");
        if (!audio && (cfg.videoWidth < 2 || cfg.videoHeight < 2 || cfg.videoWidth % 2 ||
                       cfg.videoHeight % 2 || cfg.videoWidth > 16384 || cfg.videoHeight > 16384 ||
                       cfg.videoFps < 1 || cfg.videoFps > 1000 || cfg.videoBitrateKbps < 1 ||
                       cfg.videoBitrateKbps > 2'147'483))
            return Status::failure("invalid video dimensions, frame rate or bitrate");
        const int fps = cfg.videoFps;
        int result;
        if (audio) {
            result = std::static_pointer_cast<FFmpegAudioEncodeNode>(encoder)->Init(
                {std::get<AudioCodec>(format.codec), format.clock_rate, format.channels,
                 cfg.audioBitrateKbps * 1000});
        } else {
            result = std::static_pointer_cast<FFmpegVideoEncodeNode>(encoder)->Init(
                {std::get<VideoCodec>(format.codec), cfg.videoBitrateKbps * 1000, fps, fps * 2});
        }
        if (result < 0) return Status::failure("cannot initialize encoder", result);
        if (capture) {
            result = capture->Run(device);
        } else if (audio) {
            result = placeholder->Run(AudioFrameParams{AudioSampleFormat::S16, format.clock_rate,
                                                       format.channels, format.clock_rate / 50, false});
        } else {
            result = placeholder->Run({VideoPixelFormat::YUV420P, cfg.videoWidth, cfg.videoHeight},
                                      fps, output->uri);
        }
        if (result < 0) {
            stopCapture();
            return Status::failure("cannot start " + std::string(to_string(kind)) + " capture", result);
        }
        return {};
    }

    void stopCapture() noexcept {
        if (capture) capture->Stop();
        if (placeholder) placeholder->Stop();
        if (encoder) encoder->Clear();
    }
};

SipMediaGraph::SipMediaGraph(CallId id, std::string uri, MediaRuntimeConfig config,
                             MediaSession::AudioCallbackProvider audio,
                             MediaSession::VideoCallbackProvider video)
    : output_(std::make_shared<Output>()), io_(std::make_shared<IOTransportGraph>()) {
    output_->id = std::move(id);
    output_->uri = std::move(uri);
    output_->config = std::move(config);
    output_->audio = std::move(audio);
    output_->video = std::move(video);
    AddNode(io_);
}

SipMediaGraph::~SipMediaGraph() {
    suspend();
    // Stop and join the IO worker before releasing codecs and callback ports.
    RemoveNode(io_->id());
    io_.reset();
}

Status SipMediaGraph::bind(sdp::SdpMediaDescription& capability) {
    IOTransportGraph::UdpConfig config;
    config.receive_type = MediaType::RTP;
    auto data = io_->RequestUdpPorts(config);
    config.receive_type = MediaType::RTCP;
    auto control = io_->RequestUdpPorts(config);
    if (!data || !control) return Status::failure("cannot bind RTP/RTCP sockets");
    auto track = std::make_shared<Track>(capability.kind, output_);
    track->data = *data;
    track->control = *control;
    capability.transport.dataPort = data->local.port;
    capability.transport.controlPort = control->local.port;
    tracks_.push_back(track);
    AddNode(track);
    return {};
}

Status SipMediaGraph::connect(const sdp::SdpNegotiationResult& negotiated,
                              const sdp::SdpSessionDescription& remote) {
    if (!negotiated.status.ok) return negotiated.status;
    bool accepted = false;
    for (size_t i = 0; i < negotiated.description.media.size(); ++i) {
        const auto& m = negotiated.description.media[i];
        if (m.rejected) continue;
        auto it = std::find_if(tracks_.begin(), tracks_.end(),
                               [&](const auto& t) { return t->kind == m.kind; });
        if (it == tracks_.end() || (*it)->connected)
            return Status::failure("unsupported or duplicate SDP media section");
        auto& track = **it;
        accepted = true;
        if (m.direction == MediaDirection::Inactive) {
            track.connected = true;
            continue;
        }
        const auto& transport = remote.media.at(i).transport;
        if (transport.protocol != "RTP/AVP" && transport.protocol != "RTP/AVPF")
            return Status::failure("unsupported RTP profile");
        const auto address = transport.attributes.find("connectionAddress");
        const auto& host = address == transport.attributes.end()
            ? remote.connection.address : address->second;
        // We advertise separate ports, so an optional mux offer falls back to RTP+1.
        const auto rtcp = transport.controlPort
            ? transport.controlPort : static_cast<uint16_t>(transport.dataPort + 1);
        if (!io_->SetRemote(track.data.id, {host, transport.dataPort}) ||
            !io_->SetRemote(track.control.id, {host, rtcp}))
            return Status::failure("invalid remote RTP/RTCP endpoint");
        auto status = track.configure(m);
        if (!status.ok) return status;
    }
    return accepted ? Status{} : Status::failure("no compatible media");
}

Status SipMediaGraph::start() {
    if (running_.exchange(true)) return {};
    output_->active = true;
    for (const auto& track : tracks_) {
        auto status = track->startCapture();
        if (!status.ok) {
            suspend();
            return status;
        }
    }
    try {
        timer_ = std::thread([this] {
            while (running_) {
                for (const auto& track : tracks_) track->rtp->Process();
                std::this_thread::sleep_for(20ms);
            }
        });
    } catch (const std::system_error& error) {
        suspend();
        return Status::failure(error.what());
    }
    return {};
}

void SipMediaGraph::suspend() noexcept {
    output_->active = false;
    running_ = false;
    if (timer_.joinable()) timer_.join();
    for (const auto& track : tracks_) track->stopCapture();
}

Status SipMediaGraph::setSending(MediaKind kind, bool enabled) {
    for (const auto& track : tracks_) {
        if (track->kind != kind || !track->encoder) continue;
        track->enabled = enabled;
        if (!enabled) track->stopCapture();
        else if (running_) {
            auto result = track->startCapture();
            if (!result.ok) track->enabled = false;
            return result;
        }
        return {};
    }
    return Status::failure("outgoing media track unavailable");
}

Status SipMediaGraph::setAudioMuted(bool muted) {
    return setSending(MediaKind::AUDIO, !muted);
}

Status SipMediaGraph::setVideoStopped(bool stopped) {
    return setSending(MediaKind::VIDEO, !stopped);
}

MediaStats SipMediaGraph::stats() const {
    MediaStats stats;
    stats.packetsReceived = output_->received;
    stats.bytesReceived = output_->bytes;
    stats.audioFramesDecoded = output_->audioFrames;
    stats.videoFramesDecoded = output_->videoFrames;
    for (const auto& track : tracks_) {
        if (auto sent = io_->GetSendStats(track->data.id)) {
            stats.packetsSent += sent->sent_packets;
            stats.bytesSent += sent->sent_bytes;
            stats.sendErrors += sent->dropped_packets();
        }
    }
    return stats;
}

} // namespace iris::core
