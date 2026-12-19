#include "ffmpeg_audio_encode_node.h"
#include "tools/ffmpeg_codec.h"

extern "C" {
#include <libswresample/swresample.h>
}

namespace iris::media_graph {

struct FFmpegAudioEncodeNode::AudioEncoder final : FFmpegEncoder {
    Config config;
    SwrContext* converter = nullptr;
    AVSampleFormat input_format = AV_SAMPLE_FMT_NONE;
    int input_rate = 0;
    int input_channels = 0;
    int64_t next_pts = 0;
    std::vector<uint8_t> pending;

    explicit AudioEncoder(const Config& config) : config(config) {}
    ~AudioEncoder() override { swr_free(&converter); }

    int Init() override {
        const auto id = CodecId(config.codec);
        if (id == AV_CODEC_ID_NONE || config.sample_rate <= 0 ||
            config.channels < 1 || config.channels > 2) return AVERROR(EINVAL);
        const auto* codec = id == AV_CODEC_ID_OPUS
            ? avcodec_find_encoder_by_name("libopus") : avcodec_find_encoder(id);
        if (!codec) return AVERROR_ENCODER_NOT_FOUND;
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) return AVERROR(ENOMEM);
        if (id == AV_CODEC_ID_OPUS) ctx->bit_rate = config.bitrate;
        ctx->sample_fmt = AV_SAMPLE_FMT_S16;
        ctx->sample_rate = config.sample_rate;
        ctx->time_base = microseconds;
        av_channel_layout_default(&ctx->ch_layout, config.channels);
        return avcodec_open2(ctx, codec, nullptr);
    }

    int InitConverter(const AudioFrameParams& p, AVSampleFormat format) {
        AVChannelLayout layout{};
        av_channel_layout_default(&layout, p.channels);
        int ret = swr_alloc_set_opts2(&converter, &ctx->ch_layout, ctx->sample_fmt,
                                      ctx->sample_rate, &layout, format, p.sample_rate, 0, nullptr);
        av_channel_layout_uninit(&layout);
        if (ret < 0) return ret;
        ret = swr_init(converter);
        if (ret < 0) {
            swr_free(&converter);
            return ret;
        }
        input_rate = p.sample_rate;
        input_channels = p.channels;
        input_format = format;
        return 0;
    }

    int Process(const MediaPacketPtr& input, Packets& packets) override {
        if (!input || input->type != MediaType::AUDIO || !input->payload)
            return AVERROR(EINVAL);
        const auto* p = std::get_if<AudioFrameParams>(&input->params);
        if (!p || p->channels < 1 || p->channels > AV_NUM_DATA_POINTERS ||
            p->sample_rate <= 0 || p->samples_per_channel <= 0) return AVERROR(EINVAL);
        AVSampleFormat format;
        switch (p->format) {
        case AudioSampleFormat::S16: format = p->planar ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S16; break;
        case AudioSampleFormat::S32: format = p->planar ? AV_SAMPLE_FMT_S32P : AV_SAMPLE_FMT_S32; break;
        default: return AVERROR(EINVAL);
        }
        int stride;
        const int size = av_samples_get_buffer_size(&stride, p->channels, p->samples_per_channel,
                                                    format, 1);
        if (size < 0 || input->payload->size() != static_cast<size_t>(size))
            return AVERROR(EINVAL);
        if (!converter) {
            int ret = InitConverter(*p, format);
            if (ret < 0) return ret;
        }
        if (input_format != format || input_rate != p->sample_rate || input_channels != p->channels)
            return AVERROR(EINVAL);

        const uint8_t* planes[AV_NUM_DATA_POINTERS]{};
        for (int i = 0; i < (p->planar ? p->channels : 1); ++i)
            planes[i] = input->payload->data() + i * stride;
        if (p->pts_us != kNoPts && pending.empty())
            next_pts = av_sat_sub64(p->pts_us, swr_get_delay(converter, 1'000'000));
        return Convert(planes, p->samples_per_channel, packets);
    }

    int Convert(const uint8_t** planes, int samples, Packets& packets) {
        const int capacity = swr_get_out_samples(converter, samples);
        if (capacity <= 0) return capacity;
        av_frame_unref(frame);
        frame->format = ctx->sample_fmt;
        frame->sample_rate = ctx->sample_rate;
        frame->nb_samples = capacity;
        int ret = av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout);
        if (ret < 0) return ret;
        ret = av_frame_get_buffer(frame, 0);
        if (ret < 0) return ret;
        ret = swr_convert(converter, frame->data, capacity, planes, samples);
        if (ret <= 0) return ret;
        // Opus requires fixed duration frames even when the microphone or
        // resampler delivers arbitrary sized PCM blocks. Keep the partial tail.
        if (ctx->frame_size) {
            const int stride = config.channels * sizeof(int16_t);
            const int bytes = ctx->frame_size * stride;
            pending.insert(pending.end(), frame->data[0], frame->data[0] + ret * stride);
            size_t offset = 0;
            while (pending.size() - offset >= bytes) {
                av_frame_unref(frame);
                frame->format = ctx->sample_fmt;
                frame->sample_rate = ctx->sample_rate;
                frame->nb_samples = ctx->frame_size;
                frame->pts = next_pts;
                ret = av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout);
                if (ret < 0) return ret;
                ret = av_frame_get_buffer(frame, 0);
                if (ret < 0) return ret;
                std::copy_n(pending.data() + offset, bytes, frame->data[0]);
                ret = Send(frame, packets);
                if (ret < 0) { pending.clear(); return ret; }
                offset += bytes;
                next_pts = av_add_stable(microseconds, next_pts, {1, ctx->sample_rate}, ctx->frame_size);
            }
            pending.erase(pending.begin(), pending.begin() + offset);
            return 0;
        }
        frame->nb_samples = ret;
        frame->pts = next_pts;
        next_pts = av_add_stable(microseconds, next_pts, {1, ctx->sample_rate}, ret);
        return Send(frame, packets);
    }

    int Drain(Packets& packets) override {
        if (converter) {
            // Resampling can hold a final partial block even for stateless G.711.
            int ret = Convert(nullptr, 0, packets);
            if (ret < 0) return ret;
        }
        return FFmpegEncoder::Drain(packets);
    }

    MediaParams EncodedParams() const override {
        return AudioEncodedParams{config.codec, ctx->sample_rate, ctx->ch_layout.nb_channels,
                                  packet->pts};
    }
};

FFmpegAudioEncodeNode::FFmpegAudioEncodeNode() : FFmpegCodecNode("FFmpegAudioEncodeNode") {}

int FFmpegAudioEncodeNode::Init(const Config& config) {
    return InitCodec(std::make_unique<AudioEncoder>(config));
}

} // namespace iris::media_graph
