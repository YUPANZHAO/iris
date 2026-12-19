#include "ffmpeg_video_decode_node.h"
#include "tools/ffmpeg_codec.h"

extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace iris::media_graph {

struct FFmpegVideoDecodeNode::VideoDecoder final : FFmpegDecoder {
    Config config;
    AVPixelFormat format;
    SwsContext* scale = nullptr;
    AVFrame* converted = av_frame_alloc();

    explicit VideoDecoder(const Config& config)
        : config(config), format(Format(config.video_format)) {}

    ~VideoDecoder() override {
        av_frame_free(&converted);
        sws_freeContext(scale);
    }

    int Init() override {
        if (!converted) return AVERROR(ENOMEM);
        if (format == AV_PIX_FMT_NONE) return AVERROR(EINVAL);
        switch (config.codec) {
        case VideoCodec::H264: return OpenDecoder(AV_CODEC_ID_H264);
        case VideoCodec::H265: return OpenDecoder(AV_CODEC_ID_HEVC);
        default: return AVERROR(EINVAL);
        }
    }

    bool Accept(const MediaPacketPtr& input) const override {
        if (!input || input->type != MediaType::VIDEO) return false;
        const auto* p = std::get_if<VideoEncodedParams>(&input->params);
        return p && p->codec == config.codec;
    }

    int Process(const MediaPacketPtr& input, Packets& packets) override {
        const auto& p = std::get<VideoEncodedParams>(input->params);
        return Decode(input->payload, p.pts_us, p.dts_us, packets);
    }

    int CopyFrame(MediaPacket& output) override {
        const int w = frame->width, h = frame->height;
        const int size = av_image_get_buffer_size(format, w, h, 1);
        if (size < 0) return size;
        const AVFrame* src = frame;
        if (frame->format != format) {
            scale = sws_getCachedContext(scale, w, h, static_cast<AVPixelFormat>(frame->format),
                                         w, h, format, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!scale) return AVERROR(ENOSYS);
            if (converted->width != w || converted->height != h || !converted->buf[0]) {
                av_frame_unref(converted);
                converted->width = w;
                converted->height = h;
                converted->format = format;
                int ret = av_frame_get_buffer(converted, 0);
                if (ret < 0) return ret;
            }
            int ret = sws_scale(scale, frame->data, frame->linesize, 0, h,
                                converted->data, converted->linesize);
            if (ret < 0) return ret;
            src = converted;
        }
        std::vector<uint8_t> bytes(size);
        int ret = av_image_copy_to_buffer(bytes.data(), size, src->data, src->linesize,
                                          format, w, h, 1);
        if (ret < 0) return ret;
        output.type = MediaType::VIDEO;
        output.params = VideoFrameParams{config.video_format, w, h, frame->best_effort_timestamp};
        output.payload = std::make_shared<MediaBuffer>(std::move(bytes));
        return 0;
    }
};

FFmpegVideoDecodeNode::FFmpegVideoDecodeNode() : FFmpegCodecNode("FFmpegVideoDecodeNode") {}

int FFmpegVideoDecodeNode::Init(const Config& config) {
    return InitCodec(std::make_unique<VideoDecoder>(config));
}

} // namespace iris::media_graph
