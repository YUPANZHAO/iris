#pragma once

#include "iris/media.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace iris::media::sdp {

using AttributeMap = std::map<std::string, std::string>;

struct SdpOrigin {
    std::string username = "-";
    std::uint64_t sessionId = 0;
    std::uint64_t sessionVersion = 0;
    std::string networkType = "IN";
    std::string addressType = "IP4";
    std::string unicastAddress;
};

struct SdpConnection {
    std::string networkType = "IN";
    std::string addressType = "IP4";
    std::string address;
};

struct SdpTransportParameters {
    std::string protocol = "RTP/AVP";
    std::uint16_t dataPort = 0;
    std::uint16_t controlPort = 0;
    AttributeMap attributes;
};

struct SdpHeaderExtension {
    int id = 0;
    std::string uri;
    AttributeMap attributes;
};

struct SdpMediaDescription {
    MediaKind kind = MediaKind::UNKNOW;
    std::string mid;
    MediaDirection direction = MediaDirection::SendRecv;
    SdpTransportParameters transport;
    std::vector<RtpPayloadFormat> codecs;
    std::vector<SdpHeaderExtension> headerExtensions;
    AttributeMap attributes;
    bool rejected = false;
};

struct SdpSessionDescription {
    SdpOrigin origin;
    std::string sessionName = "iris";
    SdpConnection connection;
    std::int64_t startTime = 0;
    std::int64_t stopTime = 0;
    std::vector<SdpMediaDescription> media;
    AttributeMap attributes;
};

struct SdpNegotiationResult {
    Status status;
    SdpSessionDescription description;
};

} // namespace iris::media::sdp
