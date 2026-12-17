#include "transport/rtp_engine_graph.h"

#undef NDEBUG
#include <cassert>
#include <cstring>
#include <thread>

using namespace iris::media_graph;

struct Sink : MediaPort {
    std::vector<MediaPacketPtr> packets;
    void OnPacket(MediaPacketPtr packet) override { packets.push_back(std::move(packet)); }
};

MediaPacketPtr Packet(MediaType type, MediaParams params, std::vector<uint8_t> bytes) {
    return std::make_shared<MediaPacket>(
        MediaPacket{type, params, std::make_shared<MediaBuffer>(std::move(bytes))});
}

MediaPacketPtr Payload(uint32_t timestamp) {
    return Packet(MediaType::RTP_PAYLOAD, RtpPayloadParams{timestamp, true}, {1, 2, 3});
}

uint32_t Read(const MediaPacketPtr& p, size_t offset, int count = 4) {
    assert(p->payload->size() >= offset + count);
    uint32_t value = 0;
    while (count--) value = (value << 8) | p->payload->data()[offset++];
    return value;
}

void Loopback() {
    RtpEngineGraph graph;
    assert(!graph.RequestSendPorts({123, 128}));
    assert(!graph.RequestSendPorts({123, 96, 12}));
    assert(!graph.RequestReceivePorts({123, -1}));
    auto tx = graph.RequestSendPorts({123, 101, 64, 2}).value();
    auto rx = graph.RequestReceivePorts({123, 101, 456}).value();
    auto wire = std::make_shared<Sink>();
    auto media = std::make_shared<Sink>();
    auto feedback = std::make_shared<Sink>();
    auto reports = std::make_shared<Sink>();
    tx.rtp_out->Link(wire);
    rx.media_out->Link(media);
    rx.rtcp_out->Link(feedback);
    tx.rtcp_out->Link(reports);
    assert(graph.port(tx.media_in->id()) == tx.media_in);
    assert(graph.node(rx.id)->port(rx.rtp_in->id()) == rx.rtp_in);
    tx.media_in->PushPacket(nullptr);
    tx.media_in->PushPacket(Packet(MediaType::RTP_PAYLOAD, RtpPayloadParams{}, std::vector<uint8_t>(53)));
    for (int i = 0; i < 3; ++i) tx.media_in->PushPacket(Payload(100 + 10 * i));
    assert(wire->packets.size() == 3);
    auto first = wire->packets.front();
    assert(first->type == MediaType::RTP && first->payload->size() == 15);
    assert(Read(first, 0, 2) == 0x80e5 && Read(first, 4) == 100 && Read(first, 8) == 123);
    assert(Read(first, 12, 3) == 0x010203);

    rx.rtp_in->PushPacket(Packet(MediaType::RTP, DatagramParams{}, {1, 2}));
    rx.rtp_in->PushPacket(first);
    rx.rtp_in->PushPacket(first);
    rx.rtp_in->PushPacket(wire->packets[2]);
    assert(media->packets.size() == 1 && feedback->packets.size() == 1);
    auto nack = feedback->packets.front();
    assert(Read(nack, 0, 2) == 0x81cd && Read(nack, 4) == 456 && Read(nack, 8) == 123);
    assert(Read(nack, 12, 2) == Read(wire->packets[1], 2, 2));
    tx.rtcp_in->PushPacket(nack);
    assert(wire->packets.size() == 4);
    assert(wire->packets.back()->payload == wire->packets[1]->payload);
    rx.rtp_in->PushPacket(wire->packets.back());
    assert(media->packets.size() == 3);
    for (size_t i = 0; i < 3; ++i) {
        auto& packet = media->packets[i];
        auto params = std::get<RtpPayloadParams>(packet->params);
        assert(params.timestamp == 100 + 10 * i && params.marker);
        assert(packet->type == MediaType::RTP_PAYLOAD && Read(packet, 0, 3) == 0x010203);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    graph.Process();
    assert(reports->packets.size() == 1 && feedback->packets.size() == 2);
    auto sr = reports->packets.front();
    assert(Read(sr, 1, 1) == 200 && Read(sr, 4) == 123 && Read(sr, 20) == 4);
    assert(Read(sr, 24) == 12 && Read(sr, 29, 1) == 202);
    rx.rtcp_in->PushPacket(sr);
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    graph.Process();
    auto rr = feedback->packets.back();
    assert(Read(rr, 1, 1) == 201 && Read(rr, 8) == 123 && Read(rr, 12) == 0);
    assert(Read(rr, 24) == Read(sr, 10) && Read(rr, 28) > 0);

    assert(graph.ReleasePorts(tx.id) && !graph.ReleasePorts(tx.id));
    assert(!graph.port(tx.media_in->id()) && !graph.node(tx.id));
    tx.media_in->PushPacket(Payload(500));
    assert(wire->packets.size() == 4 && graph.node(rx.id));
}

void Encoded() {
    RtpEngineGraph graph;
    auto sink = std::make_shared<Sink>();
    auto audio = graph.RequestSendPorts({123, 8, 100, 0}).value();
    audio.rtp_out->Link(sink);
    audio.media_in->PushPacket(Packet(MediaType::AUDIO,
        AudioEncodedParams{AudioCodec::PCMA, 8000, 1, 0}, std::vector<uint8_t>(160, 42)));
    assert(sink->packets.size() == 2);
    assert(Read(sink->packets[1], 4) - Read(sink->packets[0], 4) == 88);
    auto rx = graph.RequestReceivePorts({123, 8, 321}).value();
    auto decoded = std::make_shared<Sink>();
    rx.media_out->Link(decoded);
    for (auto& p : sink->packets) rx.rtp_in->PushPacket(p);
    assert(decoded->packets.size() == 2);
    assert(decoded->packets[0]->type == MediaType::AUDIO);
    assert(std::get<AudioEncodedParams>(decoded->packets[0]->params).codec == AudioCodec::PCMA);
    assert(std::get<AudioEncodedParams>(decoded->packets[1]->params).pts_us == 11000);
    assert(!graph.RegisterPayloadType(128, VideoCodec::H264));
    assert(!graph.RegisterPayloadType(96, VideoCodec::UNKNOW));
    assert(!graph.RegisterPayloadType(96, AudioCodec::PCMA, 0));
    for (auto codec : {VideoCodec::H264, VideoCodec::H265}) {
        auto video = graph.RequestSendPorts({456, 96, 64}).value();
        assert(graph.RegisterPayloadType(96, codec));
        auto receiver = graph.RequestReceivePorts({456, 96}).value();
        receiver.media_out->Link(decoded);
        decoded->packets.clear();
        sink->packets.clear();
        video.rtp_out->Link(sink);
        std::vector<uint8_t> bytes{0, 0, 0, 1, 0x65, 1};
        if (codec == VideoCodec::H265) bytes[4] = 0x26;
        bytes.resize(250, 0x42);
        video.media_in->PushPacket(Packet(MediaType::VIDEO, VideoEncodedParams{codec, 0}, bytes));
        assert(sink->packets.size() > 1);
        for (size_t i = 0; i < sink->packets.size(); ++i) {
            auto p = sink->packets[i];
            assert(p->payload->size() <= 64);
            assert(Read(p, 4) == Read(sink->packets[0], 4));
            assert((Read(p, 1, 1) >> 7) == (i + 1 == sink->packets.size()));
            assert(codec == VideoCodec::H264 ? (Read(p, 12, 1) & 31) == 28 :
                                              (Read(p, 12, 1) >> 1) == 49);
            receiver.rtp_in->PushPacket(p);
            if (i + 1 < sink->packets.size()) assert(decoded->packets.empty());
        }
        assert(decoded->packets.size() == 1);
        assert(decoded->packets[0]->type == MediaType::VIDEO);
        assert(std::get<VideoEncodedParams>(decoded->packets[0]->params).codec == codec);
        assert(std::get<VideoEncodedParams>(decoded->packets[0]->params).key_frame);
        auto result = decoded->packets.front()->payload;
        assert(result->size() == bytes.size());
        assert(std::memcmp(result->data(), bytes.data(), bytes.size()) == 0);
        // Two small NAL units are aggregated into one STAP-A or AP.
        bytes.resize(8);
        auto pair = bytes;
        pair.insert(pair.end(), bytes.begin(), bytes.end());
        sink->packets.clear();
        video.media_in->PushPacket(Packet(MediaType::VIDEO, VideoEncodedParams{codec, 40000}, pair));
        assert(sink->packets.size() == 1);
        receiver.rtp_in->PushPacket(sink->packets.front());
        assert(decoded->packets.size() == 2);
        assert(std::get<VideoEncodedParams>(decoded->packets[1]->params).pts_us == 40000);
        result = decoded->packets.back()->payload;
        assert(result->size() == pair.size());
        assert(std::memcmp(result->data(), pair.data(), pair.size()) == 0);
        graph.ReleasePorts(receiver.id);
        graph.ReleasePorts(video.id);
    }
}

void ReassemblyAfterNack() {
    RtpEngineGraph graph;
    assert(graph.RegisterPayloadType(96, VideoCodec::H264));
    auto tx = graph.RequestSendPorts({456, 96, 64}).value();
    auto rx = graph.RequestReceivePorts({456, 96}).value();
    auto wire = std::make_shared<Sink>();
    auto video = std::make_shared<Sink>();
    tx.rtp_out->Link(wire);
    rx.rtcp_out->Link(tx.rtcp_in);
    rx.media_out->Link(video);
    std::vector<uint8_t> bytes{0, 0, 0, 1, 0x65};
    bytes.resize(240, 0x45);
    tx.media_in->PushPacket(Packet(MediaType::VIDEO, VideoEncodedParams{VideoCodec::H264, 0}, bytes));
    const auto count = wire->packets.size();
    assert(count >= 3);
    rx.rtp_in->PushPacket(wire->packets[0]);

    // Renegotiating the same PT for another source must not disrupt this frame.
    assert(graph.RegisterPayloadType(96, AudioCodec::PCMU, 2));
    auto audio_tx = graph.RequestSendPorts({789, 96}).value();
    auto audio_rx = graph.RequestReceivePorts({789, 96, 321, 16000}).value();
    auto audio = std::make_shared<Sink>();
    audio_tx.rtp_out->Link(audio_rx.rtp_in);
    audio_rx.media_out->Link(audio);
    audio_tx.media_in->PushPacket(Packet(MediaType::AUDIO,
        AudioEncodedParams{AudioCodec::PCMU, 16000, 2, 0}, {1, 2, 3, 4}));
    assert(audio->packets.size() == 1);
    auto params = std::get<AudioEncodedParams>(audio->packets[0]->params);
    assert(params.codec == AudioCodec::PCMU && params.channels == 2 && params.sample_rate == 16000);

    for (size_t i = 2; i < count; ++i) rx.rtp_in->PushPacket(wire->packets[i]);
    assert(video->packets.empty() && wire->packets.size() == count + 1);
    rx.rtp_in->PushPacket(wire->packets.back());
    assert(video->packets.size() == 1);
    auto result = video->packets.front()->payload;
    assert(result->size() == bytes.size());
    assert(std::memcmp(result->data(), bytes.data(), bytes.size()) == 0);
}

void Lifecycle() {
    RtpEngineGraph graph;
    auto rx = graph.RequestReceivePorts({12, 96}).value();
    auto media = std::make_shared<Sink>();
    rx.media_out->Link(media);
    std::vector<uint8_t> wire{0x80, 96, 255, 255, 0, 0, 0, 1, 0, 0, 0, 12, 77};
    auto push = [&] { rx.rtp_in->PushPacket(Packet(MediaType::RTP, DatagramParams{}, wire)); };
    wire[11] = 13;
    push();
    wire[11] = 12;
    wire[1] = 97;
    push();
    assert(media->packets.empty());
    wire[1] = 96;
    push();
    wire[2] = wire[3] = 0;
    push();
    assert(media->packets.size() == 2);
    assert(std::get<RtpPayloadParams>(media->packets.back()->params).sequence == 0);

    struct Release : MediaPort {
        RtpEngineGraph* graph;
        NodeId stream;
        int count = 0;
        void OnPacket(MediaPacketPtr) override {
            ++count;
            assert(graph->ReleasePorts(stream));
        }
    };
    auto tx = graph.RequestSendPorts({77, 0, 40, 0, 8000}).value();
    auto release = std::make_shared<Release>();
    release->graph = &graph;
    release->stream = tx.id;
    tx.rtp_out->Link(release);
    tx.media_in->PushPacket(Packet(MediaType::AUDIO, AudioEncodedParams{AudioCodec::PCMU, 8000, 1, 0},
                                   std::vector<uint8_t>(160, 42)));
    assert(release->count == 1 && !graph.node(tx.id));
}

int main() {
    Loopback();
    Encoded();
    ReassemblyAfterNack();
    Lifecycle();
}
