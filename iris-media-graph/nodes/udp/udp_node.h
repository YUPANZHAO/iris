#pragma once

#include "media_graph.h"
#include <chrono>
#include <optional>

namespace boost::asio {
class io_context;
}
namespace boost::system {
class error_code;
}

namespace iris::media_graph {

class UdpNode final : public MediaNode, public std::enable_shared_from_this<UdpNode> {
public:
    struct Config {
        UdpEndpoint local{"0.0.0.0", 0}; // Numeric IP. Zero selects a free port.
        std::optional<UdpEndpoint> remote; // Without a peer, receive from anyone.
        MediaType receive_type = MediaType::UDP; // UDP, RTP or RTCP.
        // Capacity includes the datagram being sent. All limits must be positive.
        size_t max_queue_bytes = 256 * 1024;
        size_t max_queue_packets = 256;
        std::chrono::milliseconds max_queue_delay{100};
    };

    struct SendStats {
        size_t queued_packets = 0;
        size_t queued_bytes = 0;
        uint64_t sent_packets = 0; // Accepted by the local socket.
        uint64_t sent_bytes = 0;
        uint64_t retries = 0;
        uint64_t send_errors = 0; // Failed datagrams, excluding retries.
        uint64_t dropped_invalid = 0; // Missing peer or oversized datagram.
        uint64_t dropped_overflow = 0;
        uint64_t dropped_expired = 0;

        uint64_t dropped_packets() const {
            return dropped_invalid + dropped_overflow + dropped_expired + send_errors;
        }
    };

    struct Ports {
        NodeId id;
        UdpEndpoint local;
        MediaPortPtr send_in, receive_out;
    };

    UdpNode(boost::asio::io_context& io, Config config);
    ~UdpNode() override;

    static bool IsDatagram(MediaType type);
    std::optional<Ports> Open();
    bool SetRemote(const UdpEndpoint& remote);
    void Stop();
    SendStats Stats();

    Ports ports;

private:
    struct Input;
    struct State;
    using Clock = std::chrono::steady_clock;
    using Error = boost::system::error_code;

    void Remove(size_t index);
    void Expire(size_t first, Clock::time_point now);
    void Enqueue(MediaBufferPtr payload);
    void SendNext();
    void Sent(Error ec, size_t size);
    void Receive();
    void Received(Error ec, size_t size);

    std::mutex mutex_;
    std::unique_ptr<State> state_;
    const Config config_;
    SendStats stats_;
    bool ipv6_ = false;
};

} // namespace iris::media_graph
