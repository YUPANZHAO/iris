#include "detail/codec.h"

#include <climits>
#include <cstring>
#include <mutex>

namespace iris::media_graph {

FFmpegCodecNode::Codec::~Codec() {
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
}

AVPixelFormat FFmpegCodecNode::Codec::Format(VideoPixelFormat format) {
    switch (format) {
    case VideoPixelFormat::YUV420P: return AV_PIX_FMT_YUV420P;
    case VideoPixelFormat::NV12:    return AV_PIX_FMT_NV12;
    case VideoPixelFormat::RGB24:   return AV_PIX_FMT_RGB24;
    }
    return AV_PIX_FMT_NONE;
}

AVCodecID FFmpegCodecNode::Codec::CodecId(AudioCodec codec) {
    switch (codec) {
    case AudioCodec::Opus: return AV_CODEC_ID_OPUS;
    case AudioCodec::PCMA: return AV_CODEC_ID_PCM_ALAW;
    case AudioCodec::PCMU: return AV_CODEC_ID_PCM_MULAW;
    default: return AV_CODEC_ID_NONE;
    }
}

int FFmpegCodecNode::Encoder::Send(const AVFrame* input, Packets& packets) {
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

int FFmpegCodecNode::Encoder::Drain(Packets& packets) {
    return ctx ? Send(nullptr, packets) : 0;
}

int FFmpegCodecNode::Decoder::OpenDecoder(AVCodecID id, int sample_rate, int channels) {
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

int FFmpegCodecNode::Decoder::Decode(const MediaBufferPtr& payload, int64_t pts, int64_t dts,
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

int FFmpegCodecNode::Decoder::Send(const AVPacket* input, Packets& packets) {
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

int FFmpegCodecNode::Decoder::Drain(Packets& packets) {
    return ctx ? Send(nullptr, packets) : 0;
}

// Retained ports remain inert after Clear. No callback captures the owning node.
struct FFmpegCodecNode::InputPort final : MediaPort {
    InputPort() : MediaPort("in"), output(std::make_shared<MediaPort>("out")) {}

    std::mutex mutex;
    std::unique_ptr<Codec> codec;
    MediaPortPtr output;
    int error = 0;

    void OnPacket(MediaPacketPtr packet) override {
        Codec::Packets packets;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!codec || !codec->Accept(packet)) return;
            try {
                error = codec->Process(packet, packets);
            } catch (const std::bad_alloc&) {
                error = AVERROR(ENOMEM);
            }
        }
        Publish(packets);
    }

    // Callbacks can query or clear the node, so publish outside the mutex.
    int Publish(Codec::Packets& packets) {
        try {
            for (auto& out : packets) output->PushPacket(std::move(out));
            return 0;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            return error = AVERROR_EXTERNAL;
        }
    }
};

FFmpegCodecNode::FFmpegCodecNode(const char* name)
    : MediaNode(name), input_(std::make_shared<InputPort>()) {
    AddPort(input_);
    AddPort(input_->output);
}

FFmpegCodecNode::~FFmpegCodecNode() {
    Clear();
}

int FFmpegCodecNode::InitCodec(std::unique_ptr<Codec> codec) {
    std::lock_guard<std::mutex> lock(input_->mutex);
    if (input_->codec) return AVERROR(EBUSY);
    if (!codec->frame || !codec->packet) return input_->error = AVERROR(ENOMEM);
    input_->error = codec->Init();
    if (input_->error == 0) input_->codec = std::move(codec);
    return input_->error;
}

int FFmpegCodecNode::Clear() {
    Codec::Packets packets;
    auto input = input_;
    int ret = 0;
    {
        std::lock_guard<std::mutex> lock(input->mutex);
        if (!input->codec) return 0;
        try {
            ret = input->codec->Drain(packets);
        } catch (const std::bad_alloc&) {
            ret = AVERROR(ENOMEM);
        }
        if (ret < 0) input->error = ret;
        input->codec.reset();
    }
    int published = input->Publish(packets);
    return ret < 0 ? ret : published;
}

bool FFmpegCodecNode::running() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->codec != nullptr;
}

int FFmpegCodecNode::last_error() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->error;
}

} // namespace iris::media_graph
