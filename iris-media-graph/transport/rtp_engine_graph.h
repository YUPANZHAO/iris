#pragma once

#include "media_graph.h"
#include <optional>
#include <variant>

namespace iris::media_graph {

// One independent RTP source per request. The caller routes datagrams and
// negotiates payload types and RTP clocks. No sockets or codec negotiation.
class RtpEngineGraph final : public MediaGraph {
public:
    struct SendConfig {
        uint32_t ssrc = 0;
        int payload_type = -1;
        size_t max_packet_size = 1200; // Includes the RTP header.
        size_t history_packets = 512;   // Zero disables NACK retransmission.
        int clock_rate = 0;            // Auto: G.711 sample rate, otherwise 90000.
    };

    struct ReceiveConfig {
        uint32_t ssrc = 0;             // Remote source to accept.
        int payload_type = -1;
        uint32_t local_ssrc = 0;       // Zero generates a feedback SSRC.
        int clock_rate = 0;            // Auto: G.711 8000, otherwise 90000.
        bool nack = true;
    };

    struct SendPorts {
        NodeId id;
        MediaPortPtr media_in, rtp_out, rtcp_in, rtcp_out;
    };

    struct ReceivePorts {
        NodeId id;
        MediaPortPtr rtp_in, media_out, rtcp_in, rtcp_out;
    };

    ~RtpEngineGraph() override;

    // Negotiated mappings apply to subsequent receivers. Each receiver owns
    // its assembly state, even when several SSRCs use the same payload type.
    using Codec = std::variant<AudioCodec, VideoCodec>;
    bool RegisterPayloadType(int payload_type, Codec codec, int channels = 1);

    // Input accepts RTP_PAYLOAD (one opaque payload with RTP timestamp and
    // marker), encoded G.711, or an Annex B H.264/H.265 access unit with PTS.
    std::optional<SendPorts> RequestSendPorts(SendConfig config);

    // media_out delivers encoded audio or complete Annex B access units.
    // Unmapped types retain the generic ordered RTP_PAYLOAD interface.
    std::optional<ReceivePorts> RequestReceivePorts(ReceiveConfig config);

    bool ReleasePorts(const NodeId& id);

    // Call periodically (e.g. every 20 ms) for reports, retries and timeouts.
    void Process();

private:
    struct PayloadFormat {
        Codec codec;
        int channels = 1;
    };
    std::unordered_map<int, PayloadFormat> formats_{
        {0, {AudioCodec::PCMU}}, {8, {AudioCodec::PCMA}}};

    class Stream;
    void Register(const std::shared_ptr<Stream>& stream);
};

} // namespace iris::media_graph
