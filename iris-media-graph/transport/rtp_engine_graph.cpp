#include "rtp_engine_graph.h"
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
    bool publishing = false;

public:
    explicit Stream(std::unique_ptr<detail::RtpSession> session)
        : MediaNode("RtpStream"), session(std::move(session)) {}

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
            auto port = out->type == MediaType::RTCP ? feedback : output;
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

std::optional<RtpEngineGraph::ReceivePorts> RtpEngineGraph::RequestReceivePorts(ReceiveConfig c) {
    if (!c.ssrc || c.payload_type < 0 || c.payload_type > 127 || c.clock_rate <= 0 ||
        c.local_ssrc == c.ssrc) return {};
    while (!c.local_ssrc || c.local_ssrc == c.ssrc) c.local_ssrc = std::random_device{}();
    auto stream = std::make_shared<Stream>(std::make_unique<detail::RtpReceiver>(c));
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
