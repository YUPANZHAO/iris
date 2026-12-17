#include "sdp/sdp.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <type_traits>

using namespace iris::media_graph;

namespace {

using namespace iris::media;
using namespace iris::media::sdp;

static_assert(!std::is_abstract_v<SdpBuilder>);
static_assert(!std::is_abstract_v<SdpParser>);
static_assert(!std::is_abstract_v<SdpNegotiator>);

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

bool contains(const std::string& text, const char* value) {
    return text.find(value) != std::string::npos;
}

SdpSessionDescription makeLocalInput() {
    SdpSessionDescription input;
    input.origin.username = "iris";
    input.origin.sessionId = 123456;
    input.origin.sessionVersion = 1;
    input.origin.unicastAddress = "127.0.0.1";
    input.connection.address = "127.0.0.1";
    input.sessionName = "iris-test";
    input.attributes["group"] = "BUNDLE audio video";

    SdpMediaDescription audio;
    audio.kind = iris::MediaKind::AUDIO;
    audio.mid = "audio";
    audio.direction = MediaDirection::SendRecv;
    audio.transport.dataPort = 5000;
    audio.transport.attributes["rtcpMux"] = "true";

    RtpPayloadFormat opus;
    opus.codec = AudioCodec::Opus;
    opus.payload_type = 111;
    opus.clock_rate = 48000;
    opus.channels = 2;
    audio.codecs.push_back(opus);
    input.media.push_back(audio);

    SdpMediaDescription video;
    video.kind = iris::MediaKind::VIDEO;
    video.mid = "video";
    video.direction = MediaDirection::SendRecv;
    video.transport.dataPort = 5002;
    video.transport.attributes["rtcpMux"] = "1";

    RtpPayloadFormat h264;
    h264.codec = VideoCodec::H264;
    h264.payload_type = 96;
    h264.clock_rate = 90000;
    h264.fmtp = "packetization-mode=1;profile-level-id=42e01f";
    video.codecs.push_back(h264);

    SdpHeaderExtension extension;
    extension.id = 1;
    extension.uri = "urn:ietf:params:rtp-hdrext:sdes:mid";
    video.headerExtensions.push_back(extension);
    input.media.push_back(video);
    return input;
}

void testBuildAndParse() {
    const auto input = makeLocalInput();
    SdpNegotiator negotiator;
    const auto offer = negotiator.createOffer(input);
    require(offer.status.ok, offer.status.message.c_str());
    require(offer.description.media.size() == 2,
            "offer contains audio and video media");

    SdpBuilder builder;
    std::string text;
    const auto built = builder.build(offer.description, &text);
    require(built.ok, built.message.c_str());
    require(contains(text, "m=audio 5000 RTP/AVP 111"),
            "builder emits the audio media line");
    require(contains(text, "a=mid:audio"),
            "builder emits the audio mid");
    require(contains(text, "a=rtpmap:111 opus/48000/2"),
            "builder emits the Opus rtpmap");
    require(contains(text, "a=fmtp:96 packetization-mode=1"),
            "builder emits H.264 fmtp");
    require(contains(text, "a=rtcp-mux"),
            "builder emits RTCP mux");
    require(contains(text, "a=extmap:1 "),
            "builder emits header extensions");

    SdpSessionDescription parsed;
    SdpParser parser;
    const auto parseResult = parser.parse(text, &parsed);
    require(parseResult.ok, parseResult.message.c_str());
    require(parsed.origin.sessionId == 123456 &&
                parsed.connection.address == "127.0.0.1",
            "parser restores session identity and connection");
    require(parsed.media.size() == 2,
            "parser restores both media sections");
    require(parsed.media[0].kind == iris::MediaKind::AUDIO &&
                parsed.media[0].mid == "audio" &&
                parsed.media[0].transport.dataPort == 5000,
            "parser restores the audio section");
    require(parsed.media[0].codecs.size() == 1 &&
                parsed.media[0].codecs[0].codec == MediaCodec{AudioCodec::Opus} &&
                parsed.media[0].codecs[0].clock_rate == 48000 &&
                parsed.media[0].codecs[0].channels == 2,
            "parser restores the Opus codec");
    require(parsed.media[1].kind == iris::MediaKind::VIDEO &&
                parsed.media[1].codecs[0].codec == MediaCodec{VideoCodec::H264} &&
                parsed.media[1].codecs[0].payload_type == 96 &&
                parsed.media[1].headerExtensions.size() == 1,
            "parser restores the video codec and extension");
}

void testNegotiation() {
    const auto input = makeLocalInput();
    SdpNegotiator negotiator;
    const auto offer = negotiator.createOffer(input);
    require(offer.status.ok, offer.status.message.c_str());

    SdpSessionDescription answerInput;
    answerInput.origin.username = "answer";
    answerInput.origin.sessionId = 654321;
    answerInput.origin.unicastAddress = "192.0.2.10";
    answerInput.connection.address = "192.0.2.10";

    SdpMediaDescription audio;
    audio.kind = iris::MediaKind::AUDIO;
    audio.mid = "audio";
    audio.direction = MediaDirection::SendOnly;
    audio.transport.dataPort = 6000;
    RtpPayloadFormat opus;
    opus.codec = AudioCodec::Opus;
    opus.payload_type = 109;
    opus.clock_rate = 48000;
    opus.channels = 2;
    audio.codecs.push_back(opus);
    answerInput.media.push_back(audio);

    const auto answer =
        negotiator.createAnswer(answerInput, offer.description);
    require(answer.status.ok, answer.status.message.c_str());
    require(answer.description.media.size() == 2,
            "answer mirrors every remote media section");
    require(!answer.description.media[0].rejected &&
                answer.description.media[0].direction == MediaDirection::SendOnly &&
                answer.description.media[0].codecs.front().payload_type == 111,
            "answer selects the remote payload and negotiated direction");
    require(answer.description.media[1].rejected &&
                answer.description.media[1].kind == iris::MediaKind::VIDEO,
            "answer rejects unsupported remote media");

    const auto applied =
        negotiator.applyRemoteAnswer(input, answer.description);
    require(applied.status.ok, applied.status.message.c_str());
    require(applied.description.media[0].direction == MediaDirection::RecvOnly,
            "answer direction is applied from the offerer perspective");
    require(applied.description.media[1].rejected,
            "remote answer rejects unsupported video");

    SdpBuilder builder;
    std::string text;
    require(builder.build(answer.description, &text).ok,
            "negotiated rejected media can be built");
    require(contains(text, "m=video 0 RTP/AVP 96\r\n"),
            "rejected media uses a zero port");

    SdpSessionDescription parsed;
    SdpParser parser;
    const auto parseResult = parser.parse(text, &parsed);
    require(parseResult.ok, parseResult.message.c_str());
    require(parsed.media.size() == 2 &&
                parsed.media[1].rejected,
            "rejected media can be parsed again");
}

void testValidation() {
    SdpSessionDescription invalid;
    SdpParser parser;
    require(!parser.validate(invalid).ok,
            "empty SDP description is rejected");

    auto description = SdpSessionDescription{};
    description.connection.address = "127.0.0.1";
    SdpMediaDescription audio;
    audio.kind = iris::MediaKind::AUDIO;
    audio.transport.dataPort = 4000;
    audio.codecs.push_back(RtpPayloadFormat{});
    description.media.push_back(audio);

    SdpBuilder builder;
    std::string text;
    require(!builder.build(description, &text).ok,
            "builder rejects an invalid payload type");

    SdpSessionDescription parsed;
    require(!parser.parse("s=missing-version\r\n", &parsed).ok,
            "parser rejects SDP without a version");
}

} // namespace

int main() {
    testBuildAndParse();
    testNegotiation();
    testValidation();
    auto local = makeLocalInput();
    local.media[0].transport.attributes.clear();
    local.media[0].transport.controlPort = 6103;
    auto offer = SdpNegotiator{}.createOffer(local);
    std::string text;
    require(SdpBuilder{}.build(offer.description, &text).ok && contains(text, "a=rtcp:6103"),
            "explicit RTCP port is advertised");
    SdpSessionDescription remote;
    require(SdpParser{}.parse(text, &remote).ok && remote.media[0].transport.controlPort == 6103,
            "explicit RTCP port round trips");
    remote.media[0].direction = MediaDirection::Inactive;
    auto held = SdpNegotiator{}.createAnswer(local, remote);
    require(held.status.ok && !held.description.media[0].rejected &&
            held.description.media[0].direction == MediaDirection::Inactive && held.description.media[0].transport.dataPort,
            "inactive media retains its port for resume");
    std::cout << "SDP tests passed\n";
    return EXIT_SUCCESS;
}
