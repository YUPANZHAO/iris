#pragma once

#include "media_graph.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>

namespace webrtc {
class RtpPacket;
}

namespace iris::media_graph {

class RtpDepacketizeNode;

class RtpStreamNode final : public MediaNode {
public:
    struct SendConfig {
        uint32_t ssrc = 0;
        int payload_type = -1;
        std::size_t max_packet_size = 1200; // Includes the RTP header.
        std::size_t history_packets = 512;  // Zero disables NACK retransmission.
        int clock_rate = 0;                 // Auto: G.711 sample rate, otherwise 90000.
    };

    struct ReceiveConfig {
        uint32_t ssrc = 0;             // Remote source to accept.
        int payload_type = -1;
        uint32_t local_ssrc = 0;       // Zero generates a feedback SSRC.
        int clock_rate = 0;            // Auto: G.711 8000, otherwise 90000.
        bool nack = true;
        bool learn_ssrc = false; // Bind to first matching RTP packet if SDP omitted SSRC.
    };

    explicit RtpStreamNode(SendConfig config);
    RtpStreamNode(ReceiveConfig config, std::unique_ptr<RtpDepacketizeNode> adapter);
    ~RtpStreamNode() override;

    void Init(const std::shared_ptr<RtpStreamNode>& self);
    std::array<MediaPortPtr, 4> AllPorts() const;
    void Stop();
    void Run(const MediaPacket* packet = nullptr, bool rtcp = false);

    MediaPortPtr input, control;
    MediaPortPtr output = std::make_shared<MediaPort>();
    MediaPortPtr feedback = std::make_shared<MediaPort>();

private:
    class RtpSession {
    public:
        using Clock = std::chrono::steady_clock;
        using Time = Clock::time_point;
        virtual ~RtpSession() = default;
        virtual void Push(const MediaPacket& packet) = 0;
        virtual void Control(const MediaBuffer& wire) = 0;
        virtual void Process(Time now) = 0;
        std::deque<MediaPacketPtr> output;

    protected:
        void Emit(MediaType type, MediaBufferPtr buffer);
        Time next_report = Clock::now() + std::chrono::seconds(1);
        const std::string cname = generate_uuid();
    };

    class RtpSender final : public RtpSession {
    public:
        explicit RtpSender(SendConfig config);
        void Push(const MediaPacket& packet) override;
        void Control(const MediaBuffer& wire) override;
        void Process(Time now) override;

    private:
        void Send(webrtc::RtpPacket& packet);
        const SendConfig config;
        int clock_rate;
        uint16_t sequence;
        uint32_t timestamp_base;
        uint32_t sent = 0, octets = 0, last_timestamp = 0;
        Time last_send{};
        struct CachedPacket {
            MediaBufferPtr wire;
            uint32_t payload_size;
        };
        std::deque<CachedPacket> history;
    };

    class RtpReceiver final : public RtpSession {
    public:
        explicit RtpReceiver(ReceiveConfig config);
        ~RtpReceiver() override;
        void Push(const MediaPacket& packet) override;
        void Control(const MediaBuffer& wire) override;
        void Process(Time now) override;

    private:
        void Drain(Time now);
        void Nack();
        ReceiveConfig config;
        std::optional<int64_t> next_seq;
        struct PacketQueue;
        std::unique_ptr<PacketQueue> pending;
        Time gap_since{}, next_nack{};
        int64_t first_seq = 0, highest_seq = 0, received = 0;
        int64_t previous_expected = 0, previous_received = 0;
        uint32_t last_sr = 0;
        Time last_sr_time{};
        uint32_t transit = 0;
        double jitter = 0;
    };

    struct Input;
    std::mutex mutex;
    std::unique_ptr<RtpSession> session;
    std::unique_ptr<RtpDepacketizeNode> depacketizer;
    MediaPortPtr destination;
    bool publishing = false;
};

} // namespace iris::media_graph
