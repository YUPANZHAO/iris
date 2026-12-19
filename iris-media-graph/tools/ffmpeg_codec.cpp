#include "ffmpeg_codec.h"

#include <climits>
#include <cstring>

namespace iris::media_graph {

FFmpegCodec::~FFmpegCodec() {
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
}

AVPixelFormat FFmpegCodec::Format(VideoPixelFormat format) {
    switch (format) {
    case VideoPixelFormat::YUV420P: return AV_PIX_FMT_YUV420P;
    case VideoPixelFormat::NV12:    return AV_PIX_FMT_NV12;
    case VideoPixelFormat::RGB24:   return AV_PIX_FMT_RGB24;
    }
    return AV_PIX_FMT_NONE;
}

AVCodecID FFmpegCodec::CodecId(AudioCodec codec) {
    switch (codec) {
    case AudioCodec::Opus: return AV_CODEC_ID_OPUS;
    case AudioCodec::PCMA: return AV_CODEC_ID_PCM_ALAW;
    case AudioCodec::PCMU: return AV_CODEC_ID_PCM_MULAW;
    default: return AV_CODEC_ID_NONE;
    }
}

int FFmpegEncoder::Send(const AVFrame* input, Packets& packets) {
    int ret = avcodec_send_frame(ctx, input);
    if (ret < 0) return ret;
    while (true) {
        ret = avcodec_receive_packet(ctx, packet);
        if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) return 0;
        if (ret < 0) return ret;
        av_packet_rescale_ts(packet, ctx->time_base, microseconds);
        auto out = std::make_shared<MediaPacket>();
        out->type = ctx->codec_type == AVMEDIA_TYPE_AUDIO ? MediaType::AUDIO : MediaType::VIDEO;
        out->params = EncodedParams();
        out->payload = std::make_shared<MediaBuffer>(packet->data, packet->size);
        av_packet_unref(packet);
        packets.push_back(std::move(out));
    }
}

int FFmpegEncoder::Drain(Packets& packets) {
    return ctx ? Send(nullptr, packets) : 0;
}

int FFmpegDecoder::OpenDecoder(AVCodecID id, int sample_rate, int channels) {
    const auto* codec = avcodec_find_decoder(id);
    if (!codec) return AVERROR_DECODER_NOT_FOUND;
    ctx = avcodec_alloc_context3(codec);
    if (!ctx) return AVERROR(ENOMEM);
    ctx->pkt_timebase = microseconds;
    if (channels) {
        ctx->sample_rate = sample_rate;
        av_channel_layout_default(&ctx->ch_layout, channels);
    }
    int ret = avcodec_open2(ctx, codec, nullptr);
    if (ret < 0) avcodec_free_context(&ctx);
    return ret;
}

int FFmpegDecoder::Decode(const MediaBufferPtr& payload, int64_t pts, int64_t dts,
                          Packets& packets) {
    if (!payload || !payload->size() || payload->size() > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
        return AVERROR(EINVAL);
    // The decoder may read padding beyond the end of a compressed packet.
    int ret = av_new_packet(packet, static_cast<int>(payload->size()));
    if (ret < 0) return ret;
    std::memcpy(packet->data, payload->data(), payload->size());
    packet->pts = pts;
    packet->dts = dts;
    return Send(packet, packets);
}

int FFmpegDecoder::Send(const AVPacket* input, Packets& packets) {
    int ret = avcodec_send_packet(ctx, input);
    av_packet_unref(packet);
    if (ret < 0) return ret;
    while (true) {
        ret = avcodec_receive_frame(ctx, frame);
        if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) return 0;
        if (ret < 0) return ret;
        auto out = std::make_shared<MediaPacket>();
        ret = CopyFrame(*out);
        av_frame_unref(frame);
        if (ret < 0) return ret;
        packets.push_back(std::move(out));
    }
}

int FFmpegDecoder::Drain(Packets& packets) {
    return ctx ? Send(nullptr, packets) : 0;
}

} // namespace iris::media_graph
