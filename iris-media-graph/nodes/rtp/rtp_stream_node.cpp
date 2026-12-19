#include "rtp_stream_node.h"
#include "rtp_depacketize_node.h"

#include "modules/rtp_rtcp/source/rtp_packet.h"

#include "modules/rtp_rtcp/source/rtp_format_h264.h"
#include "modules/rtp_rtcp/source/rtp_packetizer_h265.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/rtp_rtcp/source/rtcp_packet/common_header.h"
#include "modules/rtp_rtcp/source/rtcp_packet/nack.h"
#include "modules/rtp_rtcp/source/rtcp_packet/receiver_report.h"
#include "modules/rtp_rtcp/source/rtcp_packet/sdes.h"
#include "modules/rtp_rtcp/source/rtcp_packet/sender_report.h"

#include <cmath>
#include <map>
#include <random>
#include <set>

namespace iris::media_graph {
using namespace std::chrono_literals;
namespace rtcp = webrtc::rtcp;
namespace {

// Split off whole seconds before scaling to avoid overflowing long-running PTS.
uint32_t Ticks(int64_t us, int rate) {
    return static_cast<uint32_t>(us / 1000000) * static_cast<uint32_t>(rate)
         + static_cast<uint32_t>(std::llround((us % 1000000) * double(rate) / 1000000));
}

int64_t Micros(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
}

webrtc::NtpTime NtpNow() {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return webrtc::NtpTime(static_cast<uint32_t>(us / 1000000 + 2208988800ULL),
                           static_cast<uint32_t>((uint64_t(us % 1000000) << 32) / 1000000));
}

MediaBufferPtr Compound(const rtcp::RtcpPacket& report, const std::string& cname) {
    rtcp::Sdes sdes;
    sdes.AddCName(report.sender_ssrc(), cname);
    auto bytes = report.Build();
    bytes.AppendData(sdes.Build());
    return std::make_shared<MediaBuffer>(bytes.data(), bytes.size());
}

template<class Visit>
bool ParseControl(const MediaBuffer& wire, Visit visit) {
    for (size_t pos = 0; pos < wire.size();) {
        rtcp::CommonHeader header;
        if (!header.Parse(wire.data() + pos, wire.size() - pos) || !visit(header))
            return false;
        pos += header.packet_size();
    }
    return true;
}

} // namespace

void RtpStreamNode::RtpSession::Emit(MediaType type, MediaBufferPtr buffer) {
    output.push_back(std::make_shared<MediaPacket>(
        MediaPacket{type, DatagramParams{}, std::move(buffer)}));
}

RtpStreamNode::RtpSender::RtpSender(SendConfig config)
    : config(config), clock_rate(config.clock_rate),
      sequence(static_cast<uint16_t>(std::random_device{}())),
      timestamp_base(std::random_device{}()) {}

void RtpStreamNode::RtpSender::Push(const MediaPacket& packet) {
    const auto& data = *packet.payload;
    webrtc::RtpPacketToSend rtp(nullptr, config.max_packet_size);
    rtp.SetSsrc(config.ssrc);
    rtp.SetPayloadType(static_cast<uint8_t>(config.payload_type));
    const auto capacity = rtp.MaxPayloadSize();
    if (auto p = std::get_if<RtpPayloadParams>(&packet.params)) {
        if (packet.type != MediaType::RTP_PAYLOAD || data.size() > capacity) return;
        if (!clock_rate) clock_rate = 90000;
        rtp.SetMarker(p->marker);
        rtp.SetTimestamp(p->timestamp);
        rtp.SetPayload({data.data(), data.size()});
        Send(rtp);
    } else if (auto p = std::get_if<AudioEncodedParams>(&packet.params)) {
        if (packet.type != MediaType::AUDIO || p->pts_us == kNoPts ||
            (p->codec != AudioCodec::PCMA && p->codec != AudioCodec::PCMU &&
             p->codec != AudioCodec::Opus) ||
            p->sample_rate <= 0 || (clock_rate && p->sample_rate != clock_rate) ||
            p->channels < 1 || p->channels > 2 ||
            (p->codec != AudioCodec::Opus && data.size() % p->channels)) return;
        clock_rate = p->sample_rate;
        const auto ts = timestamp_base + Ticks(p->pts_us, clock_rate);
        if (p->codec == AudioCodec::Opus) {
            if (clock_rate != 48000 || data.size() > capacity) return;
            rtp.SetTimestamp(ts);
            rtp.SetMarker(!sent);
            rtp.SetPayload({data.data(), data.size()});
            Send(rtp);
            return;
        }
        const size_t chunk = capacity - capacity % p->channels;
        for (size_t pos = 0; pos < data.size(); pos += chunk) {
            rtp.SetTimestamp(ts + static_cast<uint32_t>(pos / p->channels));
            rtp.SetMarker(!sent);
            rtp.SetPayload({data.data() + pos, std::min(chunk, data.size() - pos)});
            Send(rtp);
        }
    } else if (auto p = std::get_if<VideoEncodedParams>(&packet.params)) {
        if (packet.type != MediaType::VIDEO || p->pts_us == kNoPts ||
            data.size() > 16 * 1024 * 1024) return;
        webrtc::RtpPacketizer::PayloadSizeLimits limits;
        limits.max_payload_len = static_cast<int>(capacity);
        webrtc::ArrayView<const uint8_t> payload(data.data(), data.size());
        std::unique_ptr<webrtc::RtpPacketizer> packetizer;
        if (p->codec == VideoCodec::H264)
            packetizer = std::make_unique<webrtc::RtpPacketizerH264>(
                payload, limits, webrtc::H264PacketizationMode::NonInterleaved);
        else if (p->codec == VideoCodec::H265)
            packetizer = std::make_unique<webrtc::RtpPacketizerH265>(payload, limits);
        else return;
        if (!packetizer->NumPackets()) return;
        if (!clock_rate) clock_rate = 90000;
        rtp.SetTimestamp(timestamp_base + Ticks(p->pts_us, clock_rate));
        while (packetizer->NumPackets()) {
            rtp.SetPayloadSize(0);
            if (!packetizer->NextPacket(&rtp)) return;
            Send(rtp);
        }
    }
}

void RtpStreamNode::RtpSender::Send(webrtc::RtpPacket& packet) {
    packet.SetSequenceNumber(sequence++);
    auto buffer = std::make_shared<MediaBuffer>(packet.data(), packet.size());
    if (config.history_packets) {
        history.push_back({buffer, static_cast<uint32_t>(packet.payload_size())});
        if (history.size() > config.history_packets) history.pop_front();
    }
    Emit(MediaType::RTP, std::move(buffer));
    ++sent;
    octets += static_cast<uint32_t>(packet.payload_size());
    last_timestamp = packet.Timestamp();
    last_send = Clock::now();
}

void RtpStreamNode::RtpSender::Control(const MediaBuffer& wire) {
    if (history.empty()) return;
    std::set<size_t> requests;
    if (!ParseControl(wire, [&](const rtcp::CommonHeader& header) {
        if (header.type() != rtcp::Nack::kPacketType ||
            header.fmt() != rtcp::Nack::kFeedbackMessageType) return true;
        rtcp::Nack nack;
        if (!nack.Parse(header)) return false;
        if (nack.media_ssrc() != config.ssrc) return true;
        for (auto id : nack.packet_ids()) {
            const uint16_t distance = sequence - id;
            if (distance && distance <= history.size())
                requests.insert(history.size() - distance);
        }
        return true;
    })) return;
    // Retransmit original packets (same SSRC/sequence), without consuming
    // another sequence number or adding duplicate entries to the history.
    for (auto index : requests) {
        Emit(MediaType::RTP, history[index].wire);
        ++sent;
        octets += history[index].payload_size;
    }
}

void RtpStreamNode::RtpSender::Process(Time now) {
    if (!sent || now < next_report) return;
    rtcp::SenderReport report;
    report.SetSenderSsrc(config.ssrc);
    report.SetNtp(NtpNow());
    report.SetRtpTimestamp(last_timestamp + Ticks(Micros(now - last_send), clock_rate));
    report.SetPacketCount(sent);
    report.SetOctetCount(octets);
    Emit(MediaType::RTCP, Compound(report, cname));
    next_report = now + 1s;
}

struct RtpStreamNode::RtpReceiver::PacketQueue {
    std::map<int64_t, webrtc::RtpPacket> packets;
};

RtpStreamNode::RtpReceiver::RtpReceiver(ReceiveConfig config)
    : config(config), pending(std::make_unique<PacketQueue>()) {}

RtpStreamNode::RtpReceiver::~RtpReceiver() = default;

void RtpStreamNode::RtpReceiver::Push(const MediaPacket& packet) {
    const auto& wire = *packet.payload;
    webrtc::RtpPacket rtp;
    if (packet.type != MediaType::RTP || wire.size() > 65535 ||
        !rtp.Parse(wire.data(), wire.size()) || !rtp.Ssrc() ||
        rtp.PayloadType() != config.payload_type || rtp.Ssrc() == config.local_ssrc) return;
    if (!config.ssrc && config.learn_ssrc) config.ssrc = rtp.Ssrc();
    if (rtp.Ssrc() != config.ssrc) return;
    const auto now = Clock::now();
    if (!next_seq) {
        next_seq = rtp.SequenceNumber();
        first_seq = highest_seq = *next_seq;
    }
    const int64_t seq = *next_seq + static_cast<int16_t>(rtp.SequenceNumber() - *next_seq);
    if (seq < *next_seq || pending->packets.count(seq)) return;
    // Bound both queued data and NACK size on large sequence discontinuities.
    if (seq - *next_seq > 512) {
        pending->packets.clear();
        next_seq = seq;
    }
    const uint32_t delta = Ticks(Micros(now.time_since_epoch()), config.clock_rate)
                         - rtp.Timestamp();
    if (received)
        jitter += (std::abs(double(static_cast<int32_t>(delta - transit))) - jitter) / 16;
    transit = delta;
    ++received;
    highest_seq = std::max(highest_seq, seq);
    pending->packets.emplace(seq, std::move(rtp));
    Drain(now);
}

void RtpStreamNode::RtpReceiver::Drain(Time now) {
    while (!pending->packets.empty()) {
        auto it = pending->packets.begin();
        if (it->first != *next_seq) {
            if (gap_since == Time{}) gap_since = next_nack = now;
            if (config.nack && now - gap_since < 200ms) {
                if (now >= next_nack) {
                    Nack();
                    next_nack = now + 50ms;
                }
                break;
            }
            next_seq = it->first;
        }
        gap_since = {};
        const auto& rtp = it->second;
        if (rtp.payload_size()) {
            auto payload = rtp.payload();
            output.push_back(std::make_shared<MediaPacket>(MediaPacket{
                MediaType::RTP_PAYLOAD,
                RtpPayloadParams{rtp.Timestamp(), rtp.Marker(), rtp.SequenceNumber()},
                std::make_shared<MediaBuffer>(payload.data(), payload.size())}));
        }
        pending->packets.erase(it);
        ++*next_seq;
    }
}

void RtpStreamNode::RtpReceiver::Nack() {
    std::vector<uint16_t> lost;
    for (auto seq = *next_seq; seq < pending->packets.rbegin()->first; ++seq)
        if (!pending->packets.count(seq)) lost.push_back(static_cast<uint16_t>(seq));
    rtcp::Nack nack;
    nack.SetSenderSsrc(config.local_ssrc);
    nack.SetMediaSsrc(config.ssrc);
    nack.SetPacketIds(std::move(lost));
    auto bytes = nack.Build();
    Emit(MediaType::RTCP, std::make_shared<MediaBuffer>(bytes.data(), bytes.size()));
}

void RtpStreamNode::RtpReceiver::Control(const MediaBuffer& wire) {
    std::optional<uint32_t> sr;
    if (!ParseControl(wire, [&](const rtcp::CommonHeader& header) {
        if (header.type() != rtcp::SenderReport::kPacketType) return true;
        rtcp::SenderReport report;
        if (!report.Parse(header)) return false;
        if (report.sender_ssrc() == config.ssrc)
            sr = static_cast<uint32_t>(static_cast<uint64_t>(report.ntp()) >> 16);
        return true;
    })) return;
    if (sr) {
        last_sr = *sr;
        last_sr_time = Clock::now();
    }
}

void RtpStreamNode::RtpReceiver::Process(Time now) {
    if (!pending->packets.empty()) Drain(now);
    if (!received || now < next_report) return;

    const auto expected = highest_seq - first_seq + 1;
    const auto interval = expected - previous_expected;
    const auto lost = interval - (received - previous_received);
    previous_expected = expected;
    previous_received = received;

    rtcp::ReportBlock block;
    block.SetMediaSsrc(config.ssrc);
    block.SetExtHighestSeqNum(static_cast<uint32_t>(highest_seq));
    block.SetCumulativeLost(static_cast<int32_t>(std::min<int64_t>(expected - received, 0x7fffff)));
    block.SetFractionLost(interval && lost > 0 ? static_cast<uint8_t>(lost * 256 / interval) : 0);
    block.SetJitter(static_cast<uint32_t>(jitter));
    if (last_sr_time != Time{}) {
        block.SetLastSr(last_sr);
        block.SetDelayLastSr(Ticks(Micros(now - last_sr_time), 65536));
    }
    rtcp::ReceiverReport report;
    report.SetSenderSsrc(config.local_ssrc);
    report.AddReportBlock(block);
    Emit(MediaType::RTCP, Compound(report, cname));
    next_report = now + 1s;
}

struct RtpStreamNode::Input final : MediaPort {
    std::weak_ptr<RtpStreamNode> owner;
    bool control;

    Input(const std::shared_ptr<RtpStreamNode>& owner, bool control)
        : owner(owner), control(control) {}

    void OnPacket(MediaPacketPtr packet) override {
        if (!packet || !packet->payload || !packet->payload->size()) return;
        if (auto stream = owner.lock()) stream->Run(packet.get(), control);
    }
};

RtpStreamNode::RtpStreamNode(SendConfig config)
    : MediaNode("RtpStream"), session(std::make_unique<RtpSender>(config)),
      destination(output) {}

RtpStreamNode::RtpStreamNode(ReceiveConfig config, std::unique_ptr<RtpDepacketizeNode> adapter)
    : MediaNode("RtpStream"), session(std::make_unique<RtpReceiver>(config)),
      depacketizer(std::move(adapter)) {
    destination = depacketizer ? depacketizer->port("in") : output;
    if (depacketizer) depacketizer->port("out")->Link(output);
}

RtpStreamNode::~RtpStreamNode() = default;

void RtpStreamNode::Init(const std::shared_ptr<RtpStreamNode>& self) {
    input = std::make_shared<Input>(self, false);
    control = std::make_shared<Input>(self, true);
    for (auto& port : AllPorts()) AddPort(port);
}

std::array<MediaPortPtr, 4> RtpStreamNode::AllPorts() const {
    return {input, output, control, feedback};
}

void RtpStreamNode::Stop() {
    std::lock_guard<std::mutex> lock(mutex);
    session.reset();
    destination.reset();
    depacketizer.reset();
}

// One publisher preserves wire order. Release and synchronous feedback
// from downstream must run outside both graph and session locks.
void RtpStreamNode::Run(const MediaPacket* packet, bool rtcp) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!session) return;
    if (!packet) {
        session->Process(RtpSession::Clock::now());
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

} // namespace iris::media_graph
