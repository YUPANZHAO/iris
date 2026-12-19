#include "graph/endpoint_av_graph.h"
#include "tools/callback_port.h"

#undef NDEBUG
#include <cassert>
#include <chrono>

using namespace iris::media_graph;
using namespace std::chrono_literals;

int main() {
    std::atomic<int> audio{0}, video{0}, previews{0};
    auto pcm = std::make_shared<CallbackPort>([&](MediaPacketPtr packet) {
        const auto& frame = std::get<AudioFrameParams>(packet->params);
        assert(frame.sample_rate == 8000 && frame.channels == 1);
        ++audio;
    });
    auto pictures = std::make_shared<CallbackPort>([&](MediaPacketPtr packet) {
        const auto& frame = std::get<VideoFrameParams>(packet->params);
        assert(frame.width == 160 && frame.height == 90);
        ++video;
    });
    auto preview = std::make_shared<CallbackPort>([&](MediaPacketPtr packet) {
        assert(packet->type == MediaType::VIDEO);
        ++previews;
    });

    EndpointAVGraph::Config config;
    config.bind_address = "127.0.0.1";
    config.audio_input = config.video_input = "null";
    config.video_width = 160;
    config.video_height = 90;
    EndpointAVGraph sender(config), receiver(config);
    sender.port("preview")->Link(preview);
    receiver.port("audio")->Link(pcm);
    receiver.port("video")->Link(pictures);

    auto connect = [&](MediaType kind, RtpPayloadFormat format) {
        EndpointAVGraph::Endpoints from, to;
        assert(sender.Bind(kind, from).ok && receiver.Bind(kind, to).ok);
        assert(from.rtp.port && from.rtcp.port && from.rtp.port != from.rtcp.port);
        assert(!sender.Bind(kind, from).ok);
        auto invalid = format;
        invalid.payload_type = 128;
        assert(!sender.Connect(kind, {MediaDirection::SendOnly, invalid, to}).ok);
        assert(sender.Connect(kind, {MediaDirection::SendOnly, format, to}).ok);
        assert(!sender.Connect(kind, {MediaDirection::SendOnly, format, to}).ok);
        assert(receiver.Connect(kind, {MediaDirection::RecvOnly, format, from}).ok);
        assert(!receiver.SetSending(kind, true).ok);
    };
    connect(MediaType::AUDIO, {AudioCodec::PCMU, 0, 8000, 1});
    connect(MediaType::VIDEO, {VideoCodec::H264, 103, 90000});
    assert(receiver.Start().ok && sender.Start().ok);
    for (int i = 0; i < 150 && (!audio || !video || !previews); ++i)
        std::this_thread::sleep_for(20ms);
    sender.Suspend();
    receiver.Suspend();
    assert(audio && video && previews);
    assert(sender.GetStats().packets_sent && !sender.GetStats().video_frames_decoded);
    assert(receiver.GetStats().packets_received && !receiver.GetStats().packets_sent);
}
