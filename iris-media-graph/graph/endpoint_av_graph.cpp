#include "endpoint_av_graph.h"
#include "graph/rtp_engine_graph.h"
#include "nodes/codec/ffmpeg_audio_decode_node.h"
#include "nodes/codec/ffmpeg_audio_encode_node.h"
#include "nodes/codec/ffmpeg_video_decode_node.h"
#include "nodes/codec/ffmpeg_video_encode_node.h"
#include "nodes/source/ffmpeg_capture_node.h"
#include "nodes/source/placeholder_node.h"
#include "tools/callback_port.h"
#include "tools/device_query.h"

#include <chrono>
#include <random>

namespace iris::media_graph {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

MediaStatus resolveDevice(MediaType kind, const std::string& input,
                          FFmpegCaptureNode::Config& capture) {
    if (input == "null" || input == "empty" || input == "none") return {};
    const bool audio = kind == MediaType::AUDIO;
    auto& name = audio ? capture.audio_device : capture.video_device;
    if (input.rfind("lavfi:", 0) == 0 || input.rfind("dshow:", 0) == 0 ||
        (!audio && input.rfind("gdigrab:", 0) == 0)) {
        const auto split = input.find(':');
        capture.backend = input.substr(0, split);
        name = input.substr(split + 1);
        if (capture.backend == "dshow" && name.rfind(audio ? "audio=" : "video=", 0) == 0)
            name.erase(0, 6);
        return name.empty() ? MediaStatus::failure("empty capture device name") : MediaStatus{};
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
    return automatic ? MediaStatus{} : MediaStatus::failure("capture device was not found");
}

} // namespace

struct EndpointAVGraph::Output {
    Config config;
    MediaPortPtr audio = std::make_shared<MediaPort>("audio");
    MediaPortPtr video = std::make_shared<MediaPort>("video");
    MediaPortPtr preview = std::make_shared<MediaPort>("preview");
    std::atomic<bool> active{false};
    std::atomic<uint64_t> received{0}, bytes{0}, audioFrames{0}, videoFrames{0};

    explicit Output(Config config) : config(std::move(config)) {}
};

struct EndpointAVGraph::Track final : MediaGraph {
    MediaType kind;
    std::shared_ptr<Output> output;
    std::shared_ptr<RtpEngineGraph> rtp = std::make_shared<RtpEngineGraph>();
    std::shared_ptr<FFmpegCaptureNode> capture;
    FFmpegCaptureNode::Config device;
    std::shared_ptr<FFmpegCodecNode> encoder;
    std::shared_ptr<PlaceholderNode> placeholder;
    RtpPayloadFormat format;
    bool enabled = true;
    const Clock::time_point epoch = Clock::now();

    Track(MediaType kind, std::shared_ptr<Output> output)
        : kind(kind), output(std::move(output)) { AddNode(rtp); }

    ~Track() override { stopCapture(); }

    MediaPortPtr adapter(CallbackPort::Handler handler) {
        auto port = std::make_shared<CallbackPort>(std::move(handler));
        AddPort(port);
        return port;
    }

    MediaStatus configure(const TrackConfig& settings, const Binding& binding) {
        const auto& data = binding.data;
        const auto& control = binding.control;
        const bool audio = kind == MediaType::AUDIO;
        format = settings.format;
        if (audio != std::holds_alternative<AudioCodec>(format.codec))
            return MediaStatus::failure("codec does not match media type");
        if (format.clock_rate <= 0 || (audio && format.channels <= 0) ||
            (!audio && format.clock_rate != 90000) ||
            (format.codec == MediaCodec{AudioCodec::Opus} && format.clock_rate != 48000) ||
            !rtp->RegisterPayloadType(format))
            return MediaStatus::failure("invalid RTP format");
        const int pt = format.payload_type;
        const auto direction = settings.direction;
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
            if (!tx) return MediaStatus::failure("invalid RTP sender configuration");
            tx->rtp_out->Link(data.send_in);
            tx->rtcp_out->Link(control.send_in);
            sendControl = tx->rtcp_in;

            const auto& runtime = output->config;
            auto status = resolveDevice(kind, audio ? runtime.audio_input : runtime.video_input, device);
            if (!status.ok) return status;
            if (!device.video_device.empty() && device.backend != "lavfi") {
                device.width = runtime.video_width;
                device.height = runtime.video_height;
                device.fps = runtime.video_fps;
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
                    try { out->preview->PushPacket(packet); } catch (...) {}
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
            if (result < 0) return MediaStatus::failure("cannot initialize decoder", result);
            AddNode(decoder);
            RtpEngineGraph::ReceiveConfig config;
            config.payload_type = pt;
            config.clock_rate = format.clock_rate;
            config.local_ssrc = ssrc;
            config.learn_ssrc = true;
            auto rx = rtp->RequestReceivePorts(config);
            if (!rx) return MediaStatus::failure("invalid RTP receiver configuration");
            receiveControl = rx->rtcp_in;
            rx->rtcp_out->Link(control.send_in);
            rx->media_out->Link(decoder->port("in"));
            decoder->port("out")->Link(adapter([out = output, audio](MediaPacketPtr packet) {
                if (!out->active) return;
                if (audio) ++out->audioFrames;
                else ++out->videoFrames;
                (audio ? out->audio : out->video)->PushPacket(std::move(packet));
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
        return {};
    }

    MediaStatus startCapture() {
        if (!encoder || !enabled || encoder->running()) return {};
        const auto& cfg = output->config;
        const bool audio = kind == MediaType::AUDIO;
        if (audio && std::get<AudioCodec>(format.codec) == AudioCodec::Opus &&
            (cfg.audio_bitrate_kbps < 6 || cfg.audio_bitrate_kbps > 510))
            return MediaStatus::failure("invalid Opus bitrate");
        if (!audio && (cfg.video_width < 2 || cfg.video_height < 2 || cfg.video_width % 2 ||
                       cfg.video_height % 2 || cfg.video_width > 16384 || cfg.video_height > 16384 ||
                       cfg.video_fps < 1 || cfg.video_fps > 1000 || cfg.video_bitrate_kbps < 1 ||
                       cfg.video_bitrate_kbps > 2'147'483))
            return MediaStatus::failure("invalid video dimensions, frame rate or bitrate");
        const int fps = cfg.video_fps;
        int result;
        if (audio) {
            result = std::static_pointer_cast<FFmpegAudioEncodeNode>(encoder)->Init(
                {std::get<AudioCodec>(format.codec), format.clock_rate, format.channels,
                 std::get<AudioCodec>(format.codec) == AudioCodec::Opus
                     ? cfg.audio_bitrate_kbps * 1000 : 64000});
        } else {
            result = std::static_pointer_cast<FFmpegVideoEncodeNode>(encoder)->Init(
                {std::get<VideoCodec>(format.codec), cfg.video_bitrate_kbps * 1000, fps, fps * 2});
        }
        if (result < 0) return MediaStatus::failure("cannot initialize encoder", result);
        if (capture) {
            result = capture->Run(device);
        } else if (audio) {
            result = placeholder->Run(AudioFrameParams{AudioSampleFormat::S16, format.clock_rate,
                                                       format.channels, format.clock_rate / 50, false});
        } else {
            result = placeholder->Run({VideoPixelFormat::YUV420P, cfg.video_width, cfg.video_height},
                                      fps, cfg.placeholder_label);
        }
        if (result < 0) {
            stopCapture();
            return MediaStatus::failure("cannot start " + std::string(to_string(kind)) + " capture", result);
        }
        return {};
    }

    void stopCapture() noexcept {
        if (capture) capture->Stop();
        if (placeholder) placeholder->Stop();
        if (encoder) encoder->Clear();
    }
};

EndpointAVGraph::EndpointAVGraph(Config config)
    : output_(std::make_shared<Output>(std::move(config))),
      io_(std::make_shared<IOTransportGraph>()) {
    AddPort(output_->audio);
    AddPort(output_->video);
    AddPort(output_->preview);
    AddNode(io_);
}

EndpointAVGraph::~EndpointAVGraph() {
    Suspend();
    // Stop and join the IO worker before releasing codecs and callback ports.
    RemoveNode(io_->id());
    io_.reset();
}

MediaStatus EndpointAVGraph::Bind(MediaType kind, Endpoints& local) {
    if (running_ || (kind != MediaType::AUDIO && kind != MediaType::VIDEO) || bindings_.count(kind))
        return MediaStatus::failure("invalid or duplicate media track");
    IOTransportGraph::UdpConfig config;
    config.local.address = output_->config.bind_address;
    config.receive_type = MediaType::RTP;
    auto data = io_->RequestUdpPorts(config);
    if (!data) return MediaStatus::failure("cannot bind RTP socket");
    config.receive_type = MediaType::RTCP;
    auto control = io_->RequestUdpPorts(config);
    if (!control) {
        io_->ReleasePorts(data->id);
        return MediaStatus::failure("cannot bind RTCP socket");
    }
    local = {data->local, control->local};
    bindings_.emplace(kind, Binding{std::move(*data), std::move(*control), nullptr});
    return {};
}

MediaStatus EndpointAVGraph::Connect(MediaType kind, const TrackConfig& config) {
    auto it = bindings_.find(kind);
    if (running_ || it == bindings_.end() || it->second.track)
        return MediaStatus::failure("track unavailable for connection");
    auto& binding = it->second;
    auto track = std::make_shared<Track>(kind, output_);
    if (config.direction != MediaDirection::Inactive) {
        if (!io_->SetRemote(binding.data.id, config.remote.rtp) ||
            !io_->SetRemote(binding.control.id, config.remote.rtcp))
            return MediaStatus::failure("invalid remote RTP/RTCP endpoint");
        auto status = track->configure(config, binding);
        if (!status.ok) return status;
    }
    AddNode(track);
    binding.track = std::move(track);
    return {};
}

MediaStatus EndpointAVGraph::Start() {
    if (running_.exchange(true)) return {};
    output_->active = true;
    for (const auto& [kind, binding] : bindings_) {
        if (!binding.track) continue;
        auto status = binding.track->startCapture();
        if (!status.ok) {
            Suspend();
            return status;
        }
    }
    try {
        timer_ = std::thread([this] {
            while (running_) {
                for (const auto& [kind, binding] : bindings_) {
                    if (binding.track) binding.track->rtp->Process();
                }
                std::this_thread::sleep_for(20ms);
            }
        });
    } catch (const std::system_error& error) {
        Suspend();
        return MediaStatus::failure(error.what());
    }
    return {};
}

void EndpointAVGraph::Suspend() noexcept {
    output_->active = false;
    running_ = false;
    if (timer_.joinable()) timer_.join();
    for (const auto& [kind, binding] : bindings_) {
        if (binding.track) binding.track->stopCapture();
    }
}

MediaStatus EndpointAVGraph::SetSending(MediaType kind, bool enabled) {
    auto it = bindings_.find(kind);
    if (it == bindings_.end() || !it->second.track || !it->second.track->encoder)
        return MediaStatus::failure("outgoing media track unavailable");
    const auto& track = it->second.track;
    track->enabled = enabled;
    if (!enabled) track->stopCapture();
    else if (running_) {
        auto result = track->startCapture();
        if (!result.ok) track->enabled = false;
        return result;
    }
    return {};
}

EndpointAVGraph::Stats EndpointAVGraph::GetStats() const {
    Stats stats;
    stats.packets_received = output_->received;
    stats.bytes_received = output_->bytes;
    stats.audio_frames_decoded = output_->audioFrames;
    stats.video_frames_decoded = output_->videoFrames;
    for (const auto& [kind, binding] : bindings_) {
        if (auto sent = io_->GetSendStats(binding.data.id)) {
            stats.packets_sent += sent->sent_packets;
            stats.bytes_sent += sent->sent_bytes;
            stats.send_errors += sent->dropped_packets();
        }
    }
    return stats;
}

} // namespace iris::media_graph
