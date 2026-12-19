#include "ffmpeg_audio_decode_node.h"
#include "tools/ffmpeg_codec.h"

extern "C" {
#include <libswresample/swresample.h>
}

namespace iris::media_graph {

struct FFmpegAudioDecodeNode::AudioDecoder final : FFmpegDecoder {
    Config config;
    SwrContext* converter = nullptr;

    explicit AudioDecoder(const Config& config) : config(config) {}
    ~AudioDecoder() override { swr_free(&converter); }

    int Init() override {
        if (CodecId(config.codec) == AV_CODEC_ID_NONE ||
            (config.audio_format != AudioSampleFormat::S16 &&
             config.audio_format != AudioSampleFormat::S32))
            return AVERROR(EINVAL);
        return avcodec_find_decoder(CodecId(config.codec)) ? 0 : AVERROR_DECODER_NOT_FOUND;
    }

    bool Accept(const MediaPacketPtr& input) const override {
        if (!input || input->type != MediaType::AUDIO) return false;
        const auto* p = std::get_if<AudioEncodedParams>(&input->params);
        return p && p->codec == config.codec;
    }

    int Process(const MediaPacketPtr& input, Packets& packets) override {
        const auto& p = std::get<AudioEncodedParams>(input->params);
        if (p.sample_rate <= 0 || p.channels < 1 || p.channels > 2 ||
            !input->payload || !input->payload->size() || (p.codec != AudioCodec::Opus && input->payload->size() % p.channels))
            return AVERROR(EINVAL);
        // G.711 carries no sample rate or channel layout in the bitstream.
        if (!ctx) {
            int ret = OpenDecoder(CodecId(config.codec), p.sample_rate, p.channels);
            if (ret < 0) return ret;
        }
        if (ctx->sample_rate != p.sample_rate || ctx->ch_layout.nb_channels != p.channels)
            return AVERROR(EINVAL);
        return Decode(input->payload, p.pts_us, p.pts_us, packets);
    }

    int CopyFrame(MediaPacket& output) override {
        const auto format = config.audio_format == AudioSampleFormat::S16
            ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
        const int channels = frame->ch_layout.nb_channels;
        const int size = av_samples_get_buffer_size(nullptr, channels, frame->nb_samples, format, 1);
        if (size < 0) return size;
        if (frame->format == format) {
            output.payload = std::make_shared<MediaBuffer>(frame->data[0], size);
        } else {
            if (!converter) {
                int ret = swr_alloc_set_opts2(&converter, &frame->ch_layout, format, frame->sample_rate,
                    &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
                    frame->sample_rate, 0, nullptr);
                if (ret < 0) return ret;
                ret = swr_init(converter);
                if (ret < 0) {
                    swr_free(&converter);
                    return ret;
                }
            }
            std::vector<uint8_t> bytes(size);
            auto* dst = bytes.data();
            const uint8_t* src[] = {frame->data[0], frame->data[1]};
            int ret = swr_convert(converter, &dst, frame->nb_samples, src, frame->nb_samples);
            if (ret != frame->nb_samples) return ret < 0 ? ret : AVERROR_INVALIDDATA;
            output.payload = std::make_shared<MediaBuffer>(std::move(bytes));
        }
        output.type = MediaType::AUDIO;
        output.params = AudioFrameParams{config.audio_format, frame->sample_rate, channels,
                                         frame->nb_samples, false, frame->pts};
        return 0;
    }
};

FFmpegAudioDecodeNode::FFmpegAudioDecodeNode() : FFmpegCodecNode("FFmpegAudioDecodeNode") {}

int FFmpegAudioDecodeNode::Init(const Config& config) {
    return InitCodec(std::make_unique<AudioDecoder>(config));
}

} // namespace iris::media_graph
