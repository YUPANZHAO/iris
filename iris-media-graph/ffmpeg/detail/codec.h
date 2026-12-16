#pragma once

#include "../ffmpeg_codec_node.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace iris::media_graph {

struct FFmpegCodecNode::Codec {
    using Packets = std::vector<MediaPacketPtr>;
    static constexpr AVRational microseconds{1, 1'000'000};

    AVCodecContext* ctx = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();

    Codec() = default;
    Codec(const Codec&) = delete;
    Codec& operator=(const Codec&) = delete;
    virtual ~Codec();
    virtual int Init() = 0;
    virtual bool Accept(const MediaPacketPtr&) const { return true; }
    virtual int Process(const MediaPacketPtr& input, Packets& packets) = 0;
    virtual int Drain(Packets& packets) = 0;

    static AVPixelFormat Format(VideoPixelFormat format);
    static AVCodecID CodecId(AudioCodec codec);
};

struct FFmpegCodecNode::Encoder : Codec {
    int Send(const AVFrame* input, Packets& packets);
    int Drain(Packets& packets) override;
    virtual MediaParams EncodedParams() const = 0;
};

struct FFmpegCodecNode::Decoder : Codec {
    int OpenDecoder(AVCodecID id, int sample_rate = 0, int channels = 0);
    int Decode(const MediaBufferPtr& payload, int64_t pts, int64_t dts, Packets& packets);
    int Drain(Packets& packets) override;
    virtual int CopyFrame(MediaPacket& output) = 0;

private:
    int Send(const AVPacket* input, Packets& packets);
};

} // namespace iris::media_graph
