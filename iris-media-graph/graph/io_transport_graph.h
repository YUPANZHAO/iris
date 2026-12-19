#pragma once

#include "nodes/udp/udp_node.h"

namespace iris::media_graph {

class IOTransportGraph final : public MediaGraph {
public:
    using UdpConfig = UdpNode::Config;
    using SendStats = UdpNode::SendStats;
    using UdpPorts = UdpNode::Ports;

    IOTransportGraph();
    ~IOTransportGraph() override;

    // One socket per request. Each packet carries one complete datagram.
    std::optional<UdpPorts> RequestUdpPorts(UdpConfig config);
    // The peer is both the send destination and the accepted receive source.
    bool SetRemote(const NodeId& id, UdpEndpoint remote);
    std::optional<SendStats> GetSendStats(const NodeId& id);
    bool ReleasePorts(const NodeId& id);

private:
    struct Runtime;
    std::unique_ptr<Runtime> runtime_;
};

} // namespace iris::media_graph
