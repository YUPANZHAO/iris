#pragma once

#include "rtp_engine_graph.h"
#include "modules/rtp_rtcp/source/rtp_packet.h"

#include <chrono>
#include <deque>
#include <map>

namespace iris::media_graph::detail {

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
    explicit RtpSender(RtpEngineGraph::SendConfig config);
    void Push(const MediaPacket& packet) override;
    void Control(const MediaBuffer& wire) override;
    void Process(Time now) override;

private:
    void Send(webrtc::RtpPacket& packet);
    const RtpEngineGraph::SendConfig config;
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
    explicit RtpReceiver(RtpEngineGraph::ReceiveConfig config) : config(config) {}
    void Push(const MediaPacket& packet) override;
    void Control(const MediaBuffer& wire) override;
    void Process(Time now) override;

private:
    void Drain(Time now);
    void Nack();
    const RtpEngineGraph::ReceiveConfig config;
    std::optional<int64_t> next_seq;
    std::map<int64_t, webrtc::RtpPacket> pending;
    Time gap_since{}, next_nack{};
    int64_t first_seq = 0, highest_seq = 0, received = 0;
    int64_t previous_expected = 0, previous_received = 0;
    uint32_t last_sr = 0;
    Time last_sr_time{};
    uint32_t transit = 0;
    double jitter = 0;
};

} // namespace iris::media_graph::detail
