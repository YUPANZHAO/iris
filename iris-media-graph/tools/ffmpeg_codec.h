#pragma once

#include "media_memory.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace iris::media_graph {

struct FFmpegCodec {
    using Packets = std::vector<MediaPacketPtr>;
    static constexpr AVRational microseconds{1, 1'000'000};

    AVCodecContext* ctx = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();

    FFmpegCodec() = default;
    FFmpegCodec(const FFmpegCodec&) = delete;
    FFmpegCodec& operator=(const FFmpegCodec&) = delete;
    virtual ~FFmpegCodec();
    virtual int Init() = 0;
    virtual bool Accept(const MediaPacketPtr&) const { return true; }
    virtual int Process(const MediaPacketPtr& input, Packets& packets) = 0;
    virtual int Drain(Packets& packets) = 0;

    static AVPixelFormat Format(VideoPixelFormat format);
    static AVCodecID CodecId(AudioCodec codec);
};

struct FFmpegEncoder : FFmpegCodec {
    int Send(const AVFrame* input, Packets& packets);
    int Drain(Packets& packets) override;
    virtual MediaParams EncodedParams() const = 0;
};

struct FFmpegDecoder : FFmpegCodec {
    int OpenDecoder(AVCodecID id, int sample_rate = 0, int channels = 0);
    int Decode(const MediaBufferPtr& payload, int64_t pts, int64_t dts, Packets& packets);
    int Drain(Packets& packets) override;
    virtual int CopyFrame(MediaPacket& output) = 0;

private:
    int Send(const AVPacket* input, Packets& packets);
};

} // namespace iris::media_graph
