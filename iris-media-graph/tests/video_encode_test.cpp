#include "nodes/codec/ffmpeg_video_encode_node.h"

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
}

using namespace iris::media_graph;
using Pixel = VideoPixelFormat;
constexpr int width = 640, height = 480, count = 12;
constexpr int64_t start_us = 1'000'000, period_us = 40'000;

struct Sink : MediaPort {
    std::vector<MediaPacketPtr> packets;
    std::function<void()> callback;
    void OnPacket(MediaPacketPtr packet) override {
        packets.push_back(std::move(packet));
        if (callback) callback();
    }
};

MediaPacketPtr RawFrame(int i) {
    constexpr Pixel formats[] = {Pixel::YUV420P, Pixel::NV12, Pixel::RGB24};
    const auto format = formats[i % 3];
    const int luma = 32 + 12 * i;
    const int pixels = width * height;
    std::vector<uint8_t> data;
    if (format == Pixel::RGB24) {
        data.assign(pixels * 3, (luma - 16) * 255 / 219);
    } else {
        data.assign(pixels * 3 / 2, 128);
        std::fill_n(data.begin(), pixels, luma);
    }
    auto packet = std::make_shared<MediaPacket>();
    packet->type = MediaType::VIDEO;
    packet->params = VideoFrameParams{format, width, height,
                                      i % 2 ? kNoPts : start_us + i * period_us};
    packet->payload = std::make_shared<MediaBuffer>(std::move(data));
    return packet;
}

void Decode(const Sink& sink, VideoCodec codec) {
    auto decoder = avcodec_find_decoder(codec == VideoCodec::H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    assert(decoder);
    auto ctx = avcodec_alloc_context3(decoder);
    auto packet = av_packet_alloc();
    auto frame = av_frame_alloc();
    assert(ctx && packet && frame && avcodec_open2(ctx, decoder, nullptr) == 0);
    int decoded = 0;
    auto receive = [&] {
        int ret;
        while ((ret = avcodec_receive_frame(ctx, frame)) >= 0) {
            assert(frame->width == width && frame->height == height);
            assert(frame->pts == start_us + decoded * period_us);
            int y = frame->data[0][height / 2 * frame->linesize[0] + width / 2];
            assert(std::abs(y - (32 + 12 * decoded)) <= 6);
            ++decoded;
            av_frame_unref(frame);
        }
        assert(ret == AVERROR(EAGAIN) || ret == AVERROR_EOF);
    };
    assert(sink.packets.size() == count);
    for (const auto& out : sink.packets) {
        const auto& params = std::get<VideoEncodedParams>(out->params);
        assert(out->type == MediaType::VIDEO && params.codec == codec);
        if (out == sink.packets.front()) assert(params.key_frame);
        assert(out->payload && out->payload->size() > 0);
        assert(av_new_packet(packet, static_cast<int>(out->payload->size())) == 0);
        std::memcpy(packet->data, out->payload->data(), out->payload->size());
        packet->pts = params.pts_us;
        packet->dts = params.dts_us;
        assert(avcodec_send_packet(ctx, packet) == 0);
        av_packet_unref(packet);
        receive();
    }
    assert(avcodec_send_packet(ctx, nullptr) == 0);
    receive();
    assert(decoded == count);
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
}

void Lifecycle() {
    auto sink = std::make_shared<Sink>();
    MediaPortPtr input;
    {
        FFmpegVideoEncodeNode node;
        input = node.port("in");
        node.port("out")->Link(sink);
        assert(node.Init({VideoCodec::UNKNOW}) < 0);
        assert(node.Init({VideoCodec::H264, 0}) < 0);
        assert(!node.running());
        assert(node.Init({}) == 0 && node.running());
        assert(node.Init({}) < 0);
        input->PushPacket(nullptr);
        assert(node.last_error() < 0);
        auto bad = RawFrame(0);
        bad->type = MediaType::AUDIO;
        input->PushPacket(bad);
        assert(node.last_error() < 0);
        bad->type = MediaType::VIDEO;
        bad->payload = std::make_shared<MediaBuffer>(std::vector<uint8_t>(8));
        input->PushPacket(bad);
        assert(node.last_error() < 0 && sink->packets.empty());
        input->PushPacket(RawFrame(0));
        assert(node.last_error() == 0);
        assert(node.Clear() == 0 && node.Clear() == 0 && !node.running());
        assert(sink->packets.size() == 1);
        node.port("out")->Link(nullptr);
        assert(node.Init({}) == 0);
        input->PushPacket(RawFrame(0));
        assert(node.Clear() == 0 && sink->packets.size() == 1);

        node.port("out")->Link(sink);
        sink->callback = [&] {
            assert(node.last_error() == 0);
            assert(node.Clear() == 0);
        };
        assert(node.Init({}) == 0);
        input->PushPacket(RawFrame(0));
        assert(node.Clear() == 0 && sink->packets.size() == 2);
        sink->callback = {};
        assert(node.Init({}) == 0);
        input->PushPacket(RawFrame(0));
    }
    input->PushPacket(RawFrame(1));
    assert(sink->packets.size() == 3);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    if (std::string(argv[1]) == "lifecycle") {
        Lifecycle();
        return 0;
    }
    FFmpegVideoEncodeNode node;
    FFmpegVideoEncodeNode::Config config;
    config.codec = std::string(argv[1]) == "h264" ? VideoCodec::H264 : VideoCodec::H265;
    config.fps = 25;
    auto source = std::make_shared<MediaPort>("video");
    auto sink = std::make_shared<Sink>();
    source->Link(node.port("in"));
    node.port("out")->Link(sink);
    assert(node.Init(config) == 0);
    std::thread producer([&] {
        for (int i = 0; i < count; ++i) {
            source->PushPacket(RawFrame(i));
            assert(node.last_error() == 0);
        }
    });
    producer.join();
    assert(node.Clear() == 0 && !node.running());
    Decode(*sink, config.codec);
}
