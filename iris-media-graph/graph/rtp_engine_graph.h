#pragma once

#include "nodes/rtp/rtp_stream_node.h"
#include <optional>
#include <variant>

namespace iris::media_graph {

// One independent RTP source per request. The caller routes datagrams and
// negotiates payload types and RTP clocks. No sockets or codec negotiation.
class RtpEngineGraph final : public MediaGraph {
public:
    using SendConfig = RtpStreamNode::SendConfig;
    using ReceiveConfig = RtpStreamNode::ReceiveConfig;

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
    bool RegisterPayloadType(const RtpPayloadFormat& format);
    bool RegisterPayloadType(int payload_type, MediaCodec codec, int channels = 1);

    // Input accepts RTP_PAYLOAD (one opaque payload with RTP timestamp and
    // marker), encoded G.711/Opus, or an Annex B H.264/H.265 access unit with PTS.
    std::optional<SendPorts> RequestSendPorts(SendConfig config);

    // media_out delivers encoded audio or complete Annex B access units.
    // Unmapped types retain the generic ordered RTP_PAYLOAD interface.
    std::optional<ReceivePorts> RequestReceivePorts(ReceiveConfig config);

    bool ReleasePorts(const NodeId& id);

    // Call periodically (e.g. every 20 ms) for reports, retries and timeouts.
    void Process();

private:
    std::unordered_map<int, RtpPayloadFormat> formats_{
        {0, {AudioCodec::PCMU, 0, 8000, 1}}, {8, {AudioCodec::PCMA, 8, 8000, 1}}};

    void Register(const std::shared_ptr<RtpStreamNode>& stream);
};

} // namespace iris::media_graph
