#include "sdp/sdp.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>

namespace iris::media::sdp {
namespace {

Status failure(std::string message) {
    return Status::failure(std::move(message));
}

bool parseInteger(const std::string& text, int* value) {
    if (!value || text.empty()) {
        return false;
    }
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, *value);
    return result.ec == std::errc{} && result.ptr == end;
}

bool parseUnsigned64(const std::string& text, std::uint64_t* value) {
    if (!value || text.empty()) {
        return false;
    }
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, *value);
    return result.ec == std::errc{} && result.ptr == end;
}

std::string lower(std::string value) {
    std::transform(
        value.begin(),
        value.end(),
        value.begin(),
        [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
    return value;
}

std::string encodingName(const RtpPayloadFormat& format) {
    if (const auto* audio = std::get_if<AudioCodec>(&format.codec)) {
        switch (*audio) {
        case AudioCodec::Opus: return "opus";
        case AudioCodec::PCMA: return "PCMA";
        case AudioCodec::PCMU: return "PCMU";
        default: break;
        }
    } else {
        switch (std::get<VideoCodec>(format.codec)) {
        case VideoCodec::H264: return "H264";
        case VideoCodec::H265: return "H265";
        default: break;
        }
    }
    return format.encoding_name;
}

MediaCodec parseCodec(const std::string& encoding) {
    const auto name = lower(encoding);
    if (name == "opus") return AudioCodec::Opus;
    if (name == "pcma") return AudioCodec::PCMA;
    if (name == "pcmu") return AudioCodec::PCMU;
    if (name == "h264") return VideoCodec::H264;
    if (name == "h265") return VideoCodec::H265;
    return AudioCodec::UNKNOW;
}

MediaKind mediaKind(const std::string& text) {
    if (text == "audio") {
        return MediaKind::AUDIO;
    }
    if (text == "video") {
        return MediaKind::VIDEO;
    }
    return MediaKind::UNKNOW;
}

std::string directionText(MediaDirection direction) {
    switch (direction) {
    case MediaDirection::SendOnly:
        return "sendonly";
    case MediaDirection::RecvOnly:
        return "recvonly";
    case MediaDirection::SendRecv:
        return "sendrecv";
    case MediaDirection::Inactive:
        return "inactive";
    }
    return "inactive";
}

MediaDirection parseDirection(const std::string& text) {
    if (text == "sendonly") {
        return MediaDirection::SendOnly;
    }
    if (text == "recvonly") {
        return MediaDirection::RecvOnly;
    }
    if (text == "sendrecv") {
        return MediaDirection::SendRecv;
    }
    return MediaDirection::Inactive;
}

bool sends(MediaDirection direction) noexcept {
    return direction == MediaDirection::SendOnly ||
           direction == MediaDirection::SendRecv;
}

bool receives(MediaDirection direction) noexcept {
    return direction == MediaDirection::RecvOnly ||
           direction == MediaDirection::SendRecv;
}

// Resolve the local view of two directional capabilities. Local SendOnly
// means this endpoint can send; remote RecvOnly means the peer can receive.
MediaDirection negotiateDirection(
    MediaDirection local,
    MediaDirection remote) noexcept {
    const bool localSend = sends(local) && receives(remote);
    const bool localReceive = receives(local) && sends(remote);
    if (localSend && localReceive) {
        return MediaDirection::SendRecv;
    }
    if (localSend) {
        return MediaDirection::SendOnly;
    }
    if (localReceive) {
        return MediaDirection::RecvOnly;
    }
    return MediaDirection::Inactive;
}

bool isInternalMediaAttribute(const std::string& name) {
    static const std::set<std::string> names = {
        "bitrateKbps",
        "channels",
        "displayText",
        "frameRateDenominator",
        "frameRateNumerator",
        "height",
        "resolution",
        "rtcpMux",
        "sampleRate",
        "width",
    };
    return names.find(name) != names.end();
}

bool isTransportOnlyAttribute(const std::string& name) {
    return name == "connectionAddress" ||
           name == "controlPort" ||
           name == "rtcpMux";
}

bool enabled(const std::string& value) {
    return value == "1" || lower(value) == "true";
}

void writeAttribute(
    std::ostringstream& output,
    const std::string& name,
    const std::string& value) {
    output << "a=" << name;
    if (!value.empty()) {
        output << ":" << value;
    }
    output << "\r\n";
}

Status validateDescription(
    const SdpSessionDescription& description) {
    if (description.connection.address.empty()) {
        return failure("SDP connection address is missing");
    }
    if (description.media.empty()) {
        return failure("SDP has no media descriptions");
    }

    std::set<std::string> mids;
    for (const auto& media : description.media) {
        if (media.kind != MediaKind::AUDIO && media.kind != MediaKind::VIDEO) {
            return failure("SDP media kind is unsupported");
        }
        if (!media.mid.empty() && !mids.insert(media.mid).second) {
            return failure("SDP media mid is duplicated");
        }
        if (media.rejected) {
            continue;
        }
        if (media.transport.dataPort == 0) {
            return failure("active SDP media port is zero");
        }
        if (media.codecs.empty()) {
            return failure("active SDP media has no codec");
        }

        std::set<int> payloadTypes;
        for (const auto& codec : media.codecs) {
            if (codec.payload_type < 0 || codec.payload_type > 127) {
                return failure("SDP payload type is out of range");
            }
            if (!payloadTypes.insert(codec.payload_type).second) {
                return failure("SDP payload type is duplicated");
            }
            if (codec.clock_rate < 0 || codec.channels < 0) {
                return failure("invalid RTP clock rate or channels");
            }
        }
    }
    return {};
}

std::optional<RtpPayloadFormat> selectCodec(
    const SdpMediaDescription& local, const SdpMediaDescription& remote) {
    for (const auto& preferred : local.codecs) {
        for (const auto& offered : remote.codecs) {
            if (preferred.codec != offered.codec) continue;
            if (preferred.codec == MediaCodec{AudioCodec::UNKNOW} &&
                (preferred.encoding_name.empty() ||
                 lower(preferred.encoding_name) != lower(offered.encoding_name))) continue;
            if (preferred.clock_rate && offered.clock_rate &&
                preferred.clock_rate != offered.clock_rate) continue;
            if (preferred.channels && offered.channels &&
                preferred.channels != offered.channels) continue;
            auto selected = offered;
            if (!selected.clock_rate) selected.clock_rate = preferred.clock_rate;
            if (!selected.channels) selected.channels = preferred.channels;
            return selected;
        }
    }
    return std::nullopt;
}

SdpNegotiationResult negotiationFailure(std::string message) {
    SdpNegotiationResult result;
    result.status = failure(std::move(message));
    return result;
}

void initializeDescription(
    SdpSessionDescription* description,
    const SdpSessionDescription& local) {
    description->origin = local.origin;
    description->sessionName =
        local.sessionName.empty() ? "iris" : local.sessionName;
    description->connection = local.connection;
    description->startTime = local.startTime;
    description->stopTime = local.stopTime;
    description->attributes = local.attributes;
    if (description->origin.unicastAddress.empty()) {
        description->origin.unicastAddress =
            description->connection.address;
    }
}

const SdpMediaDescription* findLocalMedia(
    const SdpSessionDescription& local,
    const SdpMediaDescription& remote) {
    if (!remote.mid.empty()) {
        const auto byMid = std::find_if(
            local.media.begin(),
            local.media.end(),
            [&](const SdpMediaDescription& candidate) {
                return candidate.mid == remote.mid && candidate.kind == remote.kind;
            });
        if (byMid != local.media.end()) {
            return &*byMid;
        }
    }

    const auto byKind = std::find_if(
        local.media.begin(),
        local.media.end(),
        [&](const SdpMediaDescription& candidate) {
            return candidate.kind == remote.kind;
        });
    return byKind == local.media.end() ? nullptr : &*byKind;
}

SdpNegotiationResult negotiate(
    const SdpSessionDescription& local,
    const SdpSessionDescription* remote) {
    if (local.media.empty()) {
        return negotiationFailure("local SDP has no media capability");
    }
    if (local.connection.address.empty()) {
        return negotiationFailure("local SDP connection address is empty");
    }

    SdpNegotiationResult result;
    initializeDescription(&result.description, local);

    if (!remote) {
        for (const auto& capability : local.media) {
            if (capability.kind == MediaKind::UNKNOW ||
                capability.codecs.empty()) {
                continue;
            }
            auto section = capability;
            if (section.mid.empty()) section.mid = to_string(section.kind);
            result.description.media.push_back(std::move(section));
        }
        if (result.description.media.empty()) {
            return negotiationFailure(
                "local SDP has no usable media capability");
        }
        result.status = validateDescription(result.description);
        return result;
    }

    if (remote->media.empty()) {
        return negotiationFailure("remote SDP has no media");
    }

    for (const auto& remoteMedia : remote->media) {
        const auto* localMedia = findLocalMedia(local, remoteMedia);
        SdpMediaDescription section;
        section.kind = remoteMedia.kind;
        section.mid = remoteMedia.mid;
        if (section.mid.empty() && localMedia) {
            section.mid = localMedia->mid;
        }
        if (section.mid.empty()) {
            section.mid = to_string(section.kind);
        }

        auto selectedCodec = localMedia
            ? selectCodec(*localMedia, remoteMedia)
            : std::nullopt;
        auto direction = localMedia
            ? negotiateDirection(
                  localMedia->direction,
                  remoteMedia.direction)
            : MediaDirection::Inactive;

        const bool rejected =
            !localMedia ||
            remoteMedia.rejected ||
            !selectedCodec;
        if (rejected) {
            section.direction = MediaDirection::Inactive;
            section.rejected = true;
            // Even a rejected m-line must retain an offered payload format.
            section.codecs = remoteMedia.codecs;
            section.transport.dataPort = 0;
            if (localMedia) {
                section.transport = localMedia->transport;
                section.transport.dataPort = 0;
                section.headerExtensions =
                    localMedia->headerExtensions;
                section.attributes = localMedia->attributes;
            }
            result.description.media.push_back(section);
            continue;
        }

        section.direction = direction;
        section.transport = localMedia->transport;
        section.headerExtensions = localMedia->headerExtensions;
        section.attributes = localMedia->attributes;
        section.codecs.push_back(*selectedCodec);
        result.description.media.push_back(section);
    }

    if (result.description.media.empty()) {
        return negotiationFailure("no mutually supported SDP media");
    }
    result.status = validateDescription(result.description);
    return result;
}

} // namespace

Status SdpBuilder::build(
    const SdpSessionDescription& description,
    std::string* sdp) const {
    if (!sdp) {
        return failure("SDP output is null");
    }
    const auto valid = validateDescription(description);
    if (!valid.ok) {
        return valid;
    }

    const auto network = description.connection.networkType.empty()
        ? std::string("IN")
        : description.connection.networkType;
    const auto addressType = description.connection.addressType.empty()
        ? std::string("IP4")
        : description.connection.addressType;
    const auto originNetwork = description.origin.networkType.empty()
        ? network
        : description.origin.networkType;
    const auto originAddressType = description.origin.addressType.empty()
        ? addressType
        : description.origin.addressType;
    const auto originAddress =
        description.origin.unicastAddress.empty()
        ? description.connection.address
        : description.origin.unicastAddress;

    std::ostringstream output;
    output << "v=0\r\n";
    output << "o="
           << (description.origin.username.empty()
                   ? "-"
                   : description.origin.username)
           << " " << description.origin.sessionId
           << " " << description.origin.sessionVersion
           << " " << originNetwork
           << " " << originAddressType
           << " " << originAddress
           << "\r\n";
    output << "s="
           << (description.sessionName.empty()
                   ? "iris"
                   : description.sessionName)
           << "\r\n";
    output << "c=" << network << " " << addressType
           << " " << description.connection.address << "\r\n";
    output << "t=" << description.startTime
           << " " << description.stopTime << "\r\n";
    for (const auto& attribute : description.attributes) {
        writeAttribute(output, attribute.first, attribute.second);
    }

    for (const auto& media : description.media) {
        const auto protocol = media.transport.protocol.empty()
            ? std::string("RTP/AVP")
            : media.transport.protocol;
        output << "m=" << to_string(media.kind) << " "
               << (media.rejected ? 0 : media.transport.dataPort)
               << " " << protocol;
        for (const auto& codec : media.codecs) {
            output << " " << codec.payload_type;
        }
        output << "\r\n";
        output << "c=" << network << " " << addressType
               << " " << description.connection.address << "\r\n";
        if (!media.mid.empty()) {
            writeAttribute(output, "mid", media.mid);
        }
        writeAttribute(output, directionText(media.direction), {});

        if (!media.rejected) {
            for (const auto& codec : media.codecs) {
                const auto encoding = encodingName(codec);
                if (encoding.empty() || codec.clock_rate <= 0)
                    return failure("SDP codec mapping is incomplete");
                std::ostringstream mapping;
                mapping << encoding << "/" << codec.clock_rate;
                if (codec.channels) mapping << "/" << codec.channels;
                writeAttribute(
                    output,
                    "rtpmap",
                    std::to_string(codec.payload_type) + " " +
                        mapping.str());
                if (!codec.fmtp.empty()) {
                    writeAttribute(
                        output,
                        "fmtp",
                        std::to_string(codec.payload_type) + " " +
                            codec.fmtp);
                }
            }
        }

        for (const auto& attribute : media.attributes) {
            if (isInternalMediaAttribute(attribute.first)) {
                continue;
            }
            writeAttribute(
                output, attribute.first, attribute.second);
        }
        for (const auto& attribute : media.transport.attributes) {
            if (isTransportOnlyAttribute(attribute.first)) {
                continue;
            }
            writeAttribute(
                output, attribute.first, attribute.second);
        }

        const auto mediaMux =
            media.attributes.find("rtcpMux");
        const auto transportMux =
            media.transport.attributes.find("rtcpMux");
        const bool rtcpMux =
            (mediaMux != media.attributes.end() &&
             enabled(mediaMux->second)) ||
            (transportMux != media.transport.attributes.end() &&
             enabled(transportMux->second));
        if (rtcpMux) {
            writeAttribute(output, "rtcp-mux", {});
        } else if (!media.rejected && media.transport.controlPort) {
            writeAttribute(output, "rtcp", std::to_string(media.transport.controlPort));
        }

        for (const auto& extension : media.headerExtensions) {
            std::ostringstream value;
            value << extension.id << " " << extension.uri;
            for (const auto& attribute : extension.attributes) {
                value << " " << attribute.first;
                if (!attribute.second.empty()) {
                    value << "=" << attribute.second;
                }
            }
            writeAttribute(output, "extmap", value.str());
        }
    }

    *sdp = output.str();
    return {};
}

Status SdpParser::parse(
    const std::string& sdp,
    SdpSessionDescription* description) const {
    if (!description || sdp.empty()) {
        return failure("SDP input or output is empty");
    }

    SdpSessionDescription result;
    SdpMediaDescription* current = nullptr;
    auto defaultDirection = MediaDirection::SendRecv;
    bool versionSeen = false;
    std::istringstream input(sdp);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        if (line.size() < 2 || line[1] != '=') {
            return failure("invalid SDP line");
        }

        const char type = line[0];
        const auto value = line.substr(2);
        if (type == 'v') {
            if (value != "0") {
                return failure("unsupported SDP version");
            }
            versionSeen = true;
        } else if (type == 'o') {
            std::istringstream fields(value);
            std::uint64_t sessionId = 0;
            std::uint64_t version = 0;
            if (!(fields >> result.origin.username >> sessionId >>
                  version >> result.origin.networkType >>
                  result.origin.addressType >>
                  result.origin.unicastAddress)) {
                return failure("invalid SDP origin");
            }
            result.origin.sessionId = sessionId;
            result.origin.sessionVersion = version;
        } else if (type == 's') {
            result.sessionName = value;
        } else if (type == 'c') {
            std::istringstream fields(value);
            std::string network;
            std::string addressType;
            std::string address;
            if (!(fields >> network >> addressType >> address)) {
                return failure("invalid SDP connection");
            }
            if (current) {
                current->transport.attributes["connectionAddress"] =
                    address;
            } else {
                result.connection.networkType = network;
                result.connection.addressType = addressType;
                result.connection.address = address;
            }
        } else if (type == 't') {
            std::int64_t start = 0;
            std::int64_t stop = 0;
            std::istringstream fields(value);
            if (!(fields >> start >> stop)) {
                return failure("invalid SDP timing");
            }
            result.startTime = start;
            result.stopTime = stop;
        } else if (type == 'm') {
            std::istringstream fields(value);
            std::string kind;
            std::string portText;
            std::string protocol;
            if (!(fields >> kind >> portText >> protocol)) {
                return failure("invalid SDP media");
            }
            const auto slash = portText.find('/');
            if (slash != std::string::npos) {
                portText.erase(slash);
            }
            int port = 0;
            if (!parseInteger(portText, &port) ||
                port < 0 || port > 65535) {
                return failure("invalid SDP media port");
            }

            SdpMediaDescription media;
            media.kind = mediaKind(kind);
            media.direction = defaultDirection;
            media.transport.protocol = protocol;
            media.transport.dataPort =
                static_cast<std::uint16_t>(port);
            media.rejected = port == 0;

            std::string payload;
            while (fields >> payload) {
                int payloadType = 0;
                if (!parseInteger(payload, &payloadType)) {
                    media.attributes["format." + payload] = payload;
                    continue;
                }
                if (payloadType < 0 || payloadType > 127) {
                    return failure("invalid SDP payload type");
                }
                RtpPayloadFormat codec;
                codec.payload_type = payloadType;
                media.codecs.push_back(std::move(codec));
            }
            result.media.push_back(std::move(media));
            current = &result.media.back();
        } else if (type == 'a') {
            const auto separator = value.find(':');
            const auto name = value.substr(0, separator);
            const auto attribute =
                separator == std::string::npos
                ? std::string()
                : value.substr(separator + 1);

            if (name == "sendrecv" ||
                name == "sendonly" ||
                name == "recvonly" ||
                name == "inactive") {
                if (current) {
                    current->direction = parseDirection(name);
                } else {
                    defaultDirection = parseDirection(name);
                }
            } else if (name == "mid" && current) {
                current->mid = attribute;
            } else if (name == "rtcp-mux" && current) {
                current->transport.attributes["rtcpMux"] = "1";
                // Keep the explicit non-mux fallback port if one was offered.
            } else if (name == "rtcp" && current) {
                int controlPort = 0;
                if (!parseInteger(attribute.substr(0, attribute.find(' ')), &controlPort) ||
                    controlPort < 0 || controlPort > 65535) {
                    return failure("invalid SDP RTCP port");
                }
                current->transport.controlPort =
                    static_cast<std::uint16_t>(controlPort);
            } else if (name == "rtpmap" && current) {
                std::istringstream fields(attribute);
                int payloadType = -1;
                std::string mapping;
                if (!(fields >> payloadType >> mapping)) {
                    return failure("invalid SDP rtpmap");
                }
                const auto first = mapping.find('/');
                const auto second = first == std::string::npos
                    ? std::string::npos
                    : mapping.find('/', first + 1);
                const auto encoding = mapping.substr(0, first);
                if (encoding.empty()) {
                    return failure("SDP rtpmap has no encoding");
                }

                bool found = false;
                for (auto& codec : current->codecs) {
                    if (codec.payload_type != payloadType) {
                        continue;
                    }
                    codec.codec = parseCodec(encoding);
                    codec.encoding_name = encoding;
                    if (first != std::string::npos &&
                        (!parseInteger(mapping.substr(first + 1, second - first - 1), &codec.clock_rate) ||
                         codec.clock_rate <= 0)) return failure("invalid RTP clock rate");
                    if (second != std::string::npos &&
                        (!parseInteger(mapping.substr(second + 1), &codec.channels) ||
                         codec.channels <= 0)) return failure("invalid RTP channels");
                    found = true;
                }
                if (!found) {
                    return failure(
                        "SDP rtpmap payload is not listed");
                }
            } else if (name == "fmtp" && current) {
                std::istringstream fields(attribute);
                int payloadType = -1;
                std::string fmtp;
                if (!(fields >> payloadType)) {
                    return failure("invalid SDP fmtp");
                }
                std::getline(fields, fmtp);
                if (!fmtp.empty() && fmtp.front() == ' ') {
                    fmtp.erase(fmtp.begin());
                }
                for (auto& codec : current->codecs) {
                    if (codec.payload_type == payloadType) {
                        codec.fmtp = fmtp;
                    }
                }
            } else if (name == "extmap" && current) {
                std::istringstream fields(attribute);
                SdpHeaderExtension extension;
                if (!(fields >> extension.id >> extension.uri)) {
                    return failure("invalid SDP extmap");
                }
                std::string extensionAttribute;
                while (fields >> extensionAttribute) {
                    const auto equals =
                        extensionAttribute.find('=');
                    extension.attributes[
                        extensionAttribute.substr(0, equals)] =
                        equals == std::string::npos
                        ? std::string()
                        : extensionAttribute.substr(equals + 1);
                }
                current->headerExtensions.push_back(
                    std::move(extension));
            } else if (
                current &&
                (name == "ice-ufrag" ||
                 name == "ice-pwd" ||
                 name == "ice-options" ||
                 name == "fingerprint" ||
                 name == "setup")) {
                current->transport.attributes[name] = attribute;
            } else if (current) {
                current->attributes[name] = attribute;
            } else {
                result.attributes[name] = attribute;
            }
        } else if (type == 'b') {
            if (current) {
                current->attributes["bandwidth"] = value;
            } else {
                result.attributes["bandwidth"] = value;
            }
        }
    }

    if (!versionSeen) {
        return failure("SDP version is missing");
    }
    const auto valid = validate(result);
    if (!valid.ok) {
        return valid;
    }
    *description = std::move(result);
    return {};
}

Status SdpParser::validate(
    const SdpSessionDescription& description) const {
    return validateDescription(description);
}

SdpNegotiationResult SdpNegotiator::createOffer(
    const SdpSessionDescription& local) const {
    return negotiate(local, nullptr);
}

SdpNegotiationResult SdpNegotiator::createAnswer(
    const SdpSessionDescription& local,
    const SdpSessionDescription& remoteOffer) const {
    return negotiate(local, &remoteOffer);
}

SdpNegotiationResult SdpNegotiator::applyRemoteAnswer(
    const SdpSessionDescription& local,
    const SdpSessionDescription& remoteAnswer) const {
    return negotiate(local, &remoteAnswer);
}

} // namespace iris::media::sdp
