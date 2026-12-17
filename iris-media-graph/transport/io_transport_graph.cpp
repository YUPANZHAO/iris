#include "io_transport_graph.h"

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <array>
#include <deque>
#include <thread>

namespace iris::media_graph {
namespace {

namespace asio = boost::asio;
using Udp = asio::ip::udp;
using Error = boost::system::error_code;

bool IsDatagram(MediaType type) {
    return type == MediaType::UDP || type == MediaType::RTP || type == MediaType::RTCP;
}

UdpEndpoint Endpoint(const Udp::endpoint& endpoint) {
    return {endpoint.address().to_string(), endpoint.port()};
}

} // namespace

// Share a single receive thread across sockets. The context can outlive the
// graph if a downstream callback destroys the graph on the receive thread.
struct IOTransportGraph::Runtime {
    std::shared_ptr<asio::io_context> context = std::make_shared<asio::io_context>();
    asio::executor_work_guard<asio::io_context::executor_type> work{context->get_executor()};
    std::thread worker{[io = context] { io->run(); }};

    ~Runtime() {
        work.reset();
        if (worker.get_id() == std::this_thread::get_id()) worker.detach();
        else worker.join();
    }
};

class IOTransportGraph::UdpNode final : public MediaNode,
                                       public std::enable_shared_from_this<UdpNode> {
    struct Input final : MediaPort {
        std::weak_ptr<UdpNode> owner;

        explicit Input(const std::shared_ptr<UdpNode>& node) : owner(node) {}

        void OnPacket(MediaPacketPtr packet) override {
            if (!packet || !packet->payload || !IsDatagram(packet->type)) return;
            if (auto node = owner.lock()) node->Enqueue(packet->payload);
        }
    };

public:
    UdpNode(asio::io_context& io, UdpConfig config)
        : MediaNode("UdpTransport"), socket_(std::in_place, io),
          retry_(std::in_place, io), config_(std::move(config)) {}

    std::optional<UdpPorts> Open() {
        Error ec;
        auto address = asio::ip::make_address(config_.local.address, ec);
        if (ec) return {};
        Udp::endpoint local(address, config_.local.port);
        socket_->open(local.protocol(), ec);
        if (ec) return {};
        socket_->bind(local, ec);
        if (ec) return {};
        local = socket_->local_endpoint(ec);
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

    bool SetRemote(const UdpEndpoint& remote) {
        Error ec;
        auto address = asio::ip::make_address(remote.address, ec);
        if (ec || address.is_unspecified() || !remote.port || address.is_v6() != ipv6_)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        remote_ = Udp::endpoint(address, remote.port);
        return true;
    }

    void Stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        // A caller may retain the node beyond the lifetime of its io_context.
        retry_.reset();
        socket_.reset();
        queue_.clear();
        ports.receive_out->Link(nullptr);
    }

    SendStats Stats() {
        std::lock_guard<std::mutex> lock(mutex_);
        Expire(1, Clock::now());
        return stats_;
    }

    UdpPorts ports;

private:
    using Clock = std::chrono::steady_clock;
    struct Datagram {
        MediaBufferPtr payload;
        Udp::endpoint destination;
        Clock::time_point enqueued;
    };

    // All queue operations hold mutex_. A nonempty queue always has exactly
    // one send or retry pending for its front. Only waiting packets can be evicted.
    void Remove(size_t index) {
        stats_.queued_bytes -= queue_[index].payload->size();
        --stats_.queued_packets;
        queue_.erase(queue_.begin() + index);
    }

    void Expire(size_t first, Clock::time_point now) {
        while (queue_.size() > first &&
               std::chrono::duration_cast<std::chrono::milliseconds>(
                   now - queue_[first].enqueued) >= config_.max_queue_delay) {
            Remove(first);
            ++stats_.dropped_expired;
        }
    }

    void Enqueue(MediaBufferPtr payload) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!socket_) return;
        const size_t size = payload->size();
        if (!remote_ || size > (ipv6_ ? 65527u : 65507u)) {
            ++stats_.dropped_invalid;
            return;
        }
        const auto now = Clock::now();
        Expire(1, now);
        const size_t active = queue_.empty() ? 0 : queue_.front().payload->size();
        if (size > config_.max_queue_bytes - active ||
            (!queue_.empty() && config_.max_queue_packets == 1)) {
            ++stats_.dropped_overflow;
            return;
        }
        while (queue_.size() >= config_.max_queue_packets ||
               stats_.queued_bytes > config_.max_queue_bytes - size) {
            Remove(1);
            ++stats_.dropped_overflow;
        }
        queue_.push_back({std::move(payload), *remote_, now});
        stats_.queued_bytes += size;
        ++stats_.queued_packets;
        if (queue_.size() == 1) SendNext();
    }

    void SendNext() {
        Expire(0, Clock::now());
        if (queue_.empty()) return;
        const auto& front = queue_.front();
        const auto& payload = front.payload;
        // Retain the buffer even if Stop clears the queue before completion.
        socket_->async_send_to(asio::buffer(payload->data(), payload->size()), front.destination,
            [self = shared_from_this(), payload](Error ec, size_t size) {
                self->Sent(ec, size);
            });
    }

    void Sent(Error ec, size_t size) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!socket_) return;
        if (ec == asio::error::no_buffer_space || ec == asio::error::would_block ||
            ec == asio::error::try_again) {
            // Some platforms report a full send buffer even for async sends.
            // Avoid a hot loop. SendNext rechecks the original enqueue time.
            ++stats_.retries;
            retry_->expires_after(std::chrono::milliseconds(1));
            retry_->async_wait([self = shared_from_this()](Error error) {
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (!error && self->socket_) self->SendNext();
            });
            return;
        }
        if (ec || size != queue_.front().payload->size()) ++stats_.send_errors;
        else {
            ++stats_.sent_packets;
            stats_.sent_bytes += size;
        }
        Remove(0);
        SendNext();
    }

    void Receive() {
        socket_->async_receive_from(asio::buffer(buffer_), source_,
            [self = shared_from_this()](Error ec, size_t size) {
                self->Received(ec, size);
            });
    }

    void Received(Error ec, size_t size) {
        MediaPacketPtr packet;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!socket_) return;
            if (!ec && (!remote_ || *remote_ == source_)) {
                packet = std::make_shared<MediaPacket>(MediaPacket{
                    config_.receive_type, DatagramParams{Endpoint(source_)},
                    std::make_shared<MediaBuffer>(buffer_.data(), size)});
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

    std::mutex mutex_;
    std::optional<Udp::socket> socket_;
    std::optional<asio::steady_timer> retry_;
    const UdpConfig config_;
    std::deque<Datagram> queue_;
    SendStats stats_;
    bool ipv6_ = false;
    std::optional<Udp::endpoint> remote_;
    Udp::endpoint source_;
    std::array<uint8_t, 65536> buffer_;
};

IOTransportGraph::IOTransportGraph() : runtime_(std::make_unique<Runtime>()) {}

IOTransportGraph::~IOTransportGraph() {
    std::unique_ptr<Runtime> runtime;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        runtime = std::move(runtime_);
        for (auto& [id, node] : nodes_) std::static_pointer_cast<UdpNode>(node)->Stop();
    }
    // Join outside the registry lock so callbacks can finish.
}

std::optional<IOTransportGraph::UdpPorts> IOTransportGraph::RequestUdpPorts(UdpConfig config) {
    if (!IsDatagram(config.receive_type) || !config.max_queue_bytes ||
        !config.max_queue_packets || config.max_queue_delay.count() <= 0) return {};
    std::lock_guard<std::mutex> lock(registry_mutex_);
    if (!runtime_) return {};
    auto node = std::make_shared<UdpNode>(*runtime_->context, std::move(config));
    auto ports = node->Open();
    if (!ports) return {};
    nodes_.emplace(ports->id, node);
    ports_.emplace(ports->send_in->id(), ports->send_in);
    ports_.emplace(ports->receive_out->id(), ports->receive_out);
    return ports;
}

bool IOTransportGraph::SetRemote(const NodeId& id, UdpEndpoint remote) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    return it != nodes_.end() && std::static_pointer_cast<UdpNode>(it->second)->SetRemote(remote);
}

std::optional<IOTransportGraph::SendStats> IOTransportGraph::GetSendStats(const NodeId& id) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return {};
    return std::static_pointer_cast<UdpNode>(it->second)->Stats();
}

bool IOTransportGraph::ReleasePorts(const NodeId& id) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    auto node = std::static_pointer_cast<UdpNode>(it->second);
    node->Stop();
    ports_.erase(node->ports.send_in->id());
    ports_.erase(node->ports.receive_out->id());
    nodes_.erase(it);
    return true;
}

} // namespace iris::media_graph
