#include "udp_node.h"

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <array>
#include <deque>

namespace iris::media_graph {
namespace asio = boost::asio;
namespace {
using Udp = asio::ip::udp;

UdpEndpoint Endpoint(const Udp::endpoint& endpoint) {
    return {endpoint.address().to_string(), endpoint.port()};
}

} // namespace

struct UdpNode::State {
    explicit State(asio::io_context& io) : socket(std::in_place, io), retry(std::in_place, io) {}

    struct Datagram {
        MediaBufferPtr payload;
        Udp::endpoint destination;
        Clock::time_point enqueued;
    };

    std::optional<Udp::socket> socket;
    std::optional<asio::steady_timer> retry;
    std::deque<Datagram> queue;
    std::optional<Udp::endpoint> remote;
    Udp::endpoint source;
    std::array<uint8_t, 65536> buffer;
};

struct UdpNode::Input final : MediaPort {
    std::weak_ptr<UdpNode> owner;

    explicit Input(const std::shared_ptr<UdpNode>& node) : owner(node) {}

    void OnPacket(MediaPacketPtr packet) override {
        if (!packet || !packet->payload || !IsDatagram(packet->type)) return;
        if (auto node = owner.lock()) node->Enqueue(packet->payload);
    }
};

bool UdpNode::IsDatagram(MediaType type) {
    return type == MediaType::UDP || type == MediaType::RTP || type == MediaType::RTCP;
}

UdpNode::UdpNode(asio::io_context& io, Config config)
    : MediaNode("UdpTransport"), state_(std::make_unique<State>(io)), config_(std::move(config)) {}

UdpNode::~UdpNode() = default;

std::optional<UdpNode::Ports> UdpNode::Open() {
    Error ec;
    auto address = asio::ip::make_address(config_.local.address, ec);
    if (ec) return {};
    Udp::endpoint local(address, config_.local.port);
    state_->socket->open(local.protocol(), ec);
    if (ec) return {};
    state_->socket->bind(local, ec);
    if (ec) return {};
    local = state_->socket->local_endpoint(ec);
    if (ec) return {};
    ipv6_ = address.is_v6();
    if (config_.remote && !SetRemote(*config_.remote)) return {};

    ports = {id(), Endpoint(local), std::make_shared<Input>(shared_from_this()),
             std::make_shared<MediaPort>()};
    AddPort(ports.send_in);
    AddPort(ports.receive_out);
    std::lock_guard<std::mutex> lock(mutex_);
    Receive();
    return ports;
}

bool UdpNode::SetRemote(const UdpEndpoint& remote) {
    Error ec;
    auto address = asio::ip::make_address(remote.address, ec);
    if (ec || address.is_unspecified() || !remote.port || address.is_v6() != ipv6_)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    state_->remote = Udp::endpoint(address, remote.port);
    return true;
}

void UdpNode::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    // A caller may retain the node beyond the lifetime of its io_context.
    state_->retry.reset();
    state_->socket.reset();
    state_->queue.clear();
    ports.receive_out->Link(nullptr);
}

UdpNode::SendStats UdpNode::Stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    Expire(1, Clock::now());
    return stats_;
}

// All queue operations hold mutex_. A nonempty queue always has exactly
// one send or retry pending for its front. Only waiting packets can be evicted.
void UdpNode::Remove(size_t index) {
    stats_.queued_bytes -= state_->queue[index].payload->size();
    --stats_.queued_packets;
    state_->queue.erase(state_->queue.begin() + index);
}

void UdpNode::Expire(size_t first, Clock::time_point now) {
    while (state_->queue.size() > first &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               now - state_->queue[first].enqueued) >= config_.max_queue_delay) {
        Remove(first);
        ++stats_.dropped_expired;
    }
}

void UdpNode::Enqueue(MediaBufferPtr payload) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!state_->socket) return;
    const size_t size = payload->size();
    if (!state_->remote || size > (ipv6_ ? 65527u : 65507u)) {
        ++stats_.dropped_invalid;
        return;
    }
    const auto now = Clock::now();
    Expire(1, now);
    const size_t active = state_->queue.empty() ? 0 : state_->queue.front().payload->size();
    if (size > config_.max_queue_bytes - active ||
        (!state_->queue.empty() && config_.max_queue_packets == 1)) {
        ++stats_.dropped_overflow;
        return;
    }
    while (state_->queue.size() >= config_.max_queue_packets ||
           stats_.queued_bytes > config_.max_queue_bytes - size) {
        Remove(1);
        ++stats_.dropped_overflow;
    }
    state_->queue.push_back({std::move(payload), *state_->remote, now});
    stats_.queued_bytes += size;
    ++stats_.queued_packets;
    if (state_->queue.size() == 1) SendNext();
}

void UdpNode::SendNext() {
    Expire(0, Clock::now());
    if (state_->queue.empty()) return;
    const auto& front = state_->queue.front();
    const auto& payload = front.payload;
    // Retain the buffer even if Stop clears the queue before completion.
    state_->socket->async_send_to(asio::buffer(payload->data(), payload->size()), front.destination,
        [self = shared_from_this(), payload](Error ec, size_t size) {
            self->Sent(ec, size);
        });
}

void UdpNode::Sent(Error ec, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!state_->socket) return;
    if (ec == asio::error::no_buffer_space || ec == asio::error::would_block ||
        ec == asio::error::try_again) {
        // Some platforms report a full send buffer even for async sends.
        // Avoid a hot loop. SendNext rechecks the original enqueue time.
        ++stats_.retries;
        state_->retry->expires_after(std::chrono::milliseconds(1));
        state_->retry->async_wait([self = shared_from_this()](Error error) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (!error && self->state_->socket) self->SendNext();
        });
        return;
    }
    if (ec || size != state_->queue.front().payload->size()) ++stats_.send_errors;
    else {
        ++stats_.sent_packets;
        stats_.sent_bytes += size;
    }
    Remove(0);
    SendNext();
}

void UdpNode::Receive() {
    state_->socket->async_receive_from(asio::buffer(state_->buffer), state_->source,
        [self = shared_from_this()](Error ec, size_t size) {
            self->Received(ec, size);
        });
}

void UdpNode::Received(Error ec, size_t size) {
    MediaPacketPtr packet;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!state_->socket) return;
        if (!ec && (!state_->remote || *state_->remote == state_->source)) {
            packet = std::make_shared<MediaPacket>(MediaPacket{
                config_.receive_type, DatagramParams{Endpoint(state_->source)},
                std::make_shared<MediaBuffer>(state_->buffer.data(), size)});
        }
        Receive();
    }
    // Downstream may send a reply or release this node synchronously.
    if (packet) {
        try {
            ports.receive_out->PushPacket(std::move(packet));
        } catch (...) {
            // A throwing sink must not terminate the shared receive thread.
        }
    }
}

} // namespace iris::media_graph
