#include "rtp_engine_graph.h"
#include "rtp_depacketize_node.h"
#include "rtp_session.h"

#include <array>
#include <random>

namespace iris::media_graph {

class RtpEngineGraph::Stream final : public MediaNode {
    struct Input final : MediaPort {
        std::weak_ptr<Stream> owner;
        bool control;

        Input(const std::shared_ptr<Stream>& owner, bool control)
            : owner(owner), control(control) {}

        void OnPacket(MediaPacketPtr packet) override {
            if (!packet || !packet->payload || !packet->payload->size()) return;
            if (auto stream = owner.lock()) stream->Run(packet.get(), control);
        }
    };

    std::mutex mutex;
    std::unique_ptr<detail::RtpSession> session;
    std::unique_ptr<RtpDepacketizeNode> depacketizer;
    MediaPortPtr destination;
    bool publishing = false;

public:
    explicit Stream(std::unique_ptr<detail::RtpSession> session,
                    std::unique_ptr<RtpDepacketizeNode> adapter = {})
        : MediaNode("RtpStream"), session(std::move(session)),
          depacketizer(std::move(adapter)) {
        destination = depacketizer ? depacketizer->port("in") : output;
        if (depacketizer) depacketizer->port("out")->Link(output);
    }

    void Init(const std::shared_ptr<Stream>& self) {
        input = std::make_shared<Input>(self, false);
        control = std::make_shared<Input>(self, true);
        for (auto& port : AllPorts()) AddPort(port);
    }

    std::array<MediaPortPtr, 4> AllPorts() const {
        return {input, output, control, feedback};
    }

    void Stop() {
        std::lock_guard<std::mutex> lock(mutex);
        session.reset();
        destination.reset();
        depacketizer.reset();
    }

    // One publisher preserves wire order. Release and synchronous feedback
    // from downstream must run outside both graph and session locks.
    void Run(const MediaPacket* packet = nullptr, bool rtcp = false) {
        std::unique_lock<std::mutex> lock(mutex);
        if (!session) return;
        if (!packet) {
            session->Process(detail::RtpSession::Clock::now());
        } else if (!rtcp) {
            session->Push(*packet);
        } else if (packet->type == MediaType::RTCP && packet->payload->size() <= 65535) {
            session->Control(*packet->payload);
        }
        if (publishing) return;
        publishing = true;
        while (session && !session->output.empty()) {
            auto out = std::move(session->output.front());
            session->output.pop_front();
            auto port = out->type == MediaType::RTCP ? feedback : destination;
            lock.unlock();
            try {
                port->PushPacket(std::move(out));
            } catch (...) {
                lock.lock();
                publishing = false;
                throw;
            }
            lock.lock();
        }
        publishing = false;
    }

    MediaPortPtr input, control;
    MediaPortPtr output = std::make_shared<MediaPort>();
    MediaPortPtr feedback = std::make_shared<MediaPort>();
};

RtpEngineGraph::~RtpEngineGraph() {
    for (auto& [id, node] : nodes_) std::static_pointer_cast<Stream>(node)->Stop();
}

void RtpEngineGraph::Register(const std::shared_ptr<Stream>& stream) {
    stream->Init(stream);
    std::lock_guard<std::mutex> lock(registry_mutex_);
    nodes_.emplace(stream->id(), stream);
    for (auto& port : stream->AllPorts()) ports_.emplace(port->id(), port);
}

std::optional<RtpEngineGraph::SendPorts> RtpEngineGraph::RequestSendPorts(SendConfig c) {
    if (!c.ssrc || c.payload_type < 0 || c.payload_type > 127 || c.clock_rate < 0 ||
        c.max_packet_size < 16 || c.max_packet_size > 65535 || c.history_packets > 32768)
        return {};
    auto stream = std::make_shared<Stream>(std::make_unique<detail::RtpSender>(c));
    Register(stream);
    return SendPorts{stream->id(), stream->input, stream->output, stream->control, stream->feedback};
}

bool RtpEngineGraph::RegisterPayloadType(int payload_type, MediaCodec codec, int channels) {
    if (channels <= 0) return false;
    return RegisterPayloadType({codec, payload_type, 0, channels});
}

bool RtpEngineGraph::RegisterPayloadType(const RtpPayloadFormat& format) {
    const auto& codec = format.codec;
    const int payload_type = format.payload_type;
    const int channels = format.channels ? format.channels : 1;
    if (format.clock_rate < 0) return false;
    if (payload_type < 0 || payload_type > 127) return false;
    if (auto audio = std::get_if<AudioCodec>(&codec)) {
        if ((*audio != AudioCodec::PCMA && *audio != AudioCodec::PCMU &&
             *audio != AudioCodec::Opus) ||
            channels < 1 || channels > 2) return false;
    } else {
        auto video = std::get<VideoCodec>(codec);
        if ((video != VideoCodec::H264 && video != VideoCodec::H265) || channels != 1)
            return false;
    }
    std::lock_guard<std::mutex> lock(registry_mutex_);
    formats_[payload_type] = format;
    formats_[payload_type].channels = channels;
    return true;
}

std::optional<RtpEngineGraph::ReceivePorts> RtpEngineGraph::RequestReceivePorts(ReceiveConfig c) {
    if ((!c.ssrc && !c.learn_ssrc) || c.payload_type < 0 || c.payload_type > 127 ||
        c.clock_rate < 0 || (c.ssrc && c.local_ssrc == c.ssrc)) return {};
    std::optional<RtpPayloadFormat> format;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        auto it = formats_.find(c.payload_type);
        if (it != formats_.end()) format = it->second;
    }
    std::unique_ptr<RtpDepacketizeNode> depacketizer;
    if (format && !c.clock_rate) c.clock_rate = format->clock_rate;
    if (format && std::holds_alternative<AudioCodec>(format->codec)) {
        const bool opus = std::get<AudioCodec>(format->codec) == AudioCodec::Opus;
        if (!c.clock_rate) c.clock_rate = opus ? 48000 : 8000;
        if (opus && c.clock_rate != 48000) return {};
        depacketizer = std::make_unique<RtpDepacketizeNode>(
            std::get<AudioCodec>(format->codec), c.clock_rate, format->channels);
    } else {
        if (!c.clock_rate) c.clock_rate = 90000;
        if (format) {
            if (c.clock_rate != 90000) return {};
            depacketizer = std::make_unique<RtpDepacketizeNode>(std::get<VideoCodec>(format->codec));
        }
    }
    while (!c.local_ssrc || c.local_ssrc == c.ssrc) c.local_ssrc = std::random_device{}();
    auto stream = std::make_shared<Stream>(std::make_unique<detail::RtpReceiver>(c),
                                           std::move(depacketizer));
    Register(stream);
    return ReceivePorts{stream->id(), stream->input, stream->output, stream->control, stream->feedback};
}

bool RtpEngineGraph::ReleasePorts(const NodeId& id) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    auto stream = std::static_pointer_cast<Stream>(it->second);
    stream->Stop();
    for (auto& port : stream->AllPorts()) ports_.erase(port->id());
    nodes_.erase(it);
    return true;
}

void RtpEngineGraph::Process() {
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        for (auto& [id, node] : nodes_)
            streams.push_back(std::static_pointer_cast<Stream>(node));
    }
    for (auto& stream : streams) stream->Run();
}

} // namespace iris::media_graph
