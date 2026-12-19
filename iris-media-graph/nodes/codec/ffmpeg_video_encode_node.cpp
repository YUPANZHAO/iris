#include "ffmpeg_video_encode_node.h"
#include "tools/ffmpeg_codec.h"

#include <condition_variable>
#include <future>
#include <string_view>
#include <thread>

extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace iris::media_graph {

struct FFmpegVideoEncodeNode::VideoEncoder final : FFmpegEncoder {
    Config config;
    const AVCodec* codec = nullptr;
    AVFrame* source = av_frame_alloc();
    SwsContext* scale = nullptr;
    int64_t next_pts = 0;

    // DirectShow can put the producer thread in a single-threaded COM apartment.
    // Media Foundation needs a separate thread for its MTA from open through close.
    std::thread worker;
    std::mutex mutex;
    std::condition_variable wake;
    std::packaged_task<int()> pending;
    bool stopping = false;

    explicit VideoEncoder(const Config& config) : config(config) {}
    ~VideoEncoder() override {
        if (worker.joinable()) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
            }
            wake.notify_one();
            worker.join();
        }
        sws_freeContext(scale);
        av_frame_free(&source);
    }

    void Work() {
        for (;;) {
            std::packaged_task<int()> task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] { return stopping || pending.valid(); });
                if (stopping) break;
                task = std::move(pending);
            }
            task();
        }
        avcodec_free_context(&ctx);
    }

    // The input port serializes calls. Keep callbacks on the producer thread.
    template<class Fn>
    int Invoke(Fn fn) {
        if (!worker.joinable()) return fn();
        std::packaged_task<int()> task(std::move(fn));
        auto result = task.get_future();
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending = std::move(task);
        }
        wake.notify_one();
        return result.get();
    }

    int Init() override {
        if (config.bitrate <= 0 || config.fps <= 0 || config.gop_size <= 0 ||
            (config.codec != VideoCodec::H264 && config.codec != VideoCodec::H265))
            return AVERROR(EINVAL);
        if (!source) return AVERROR(ENOMEM);
        codec = Find(config.codec);
        if (!codec) return AVERROR_ENCODER_NOT_FOUND;
        const std::string_view name = codec->name;
        if (name == "h264_mf" || name == "hevc_mf") {
            try {
                worker = std::thread(&VideoEncoder::Work, this);
            } catch (const std::system_error&) {
                return AVERROR(EAGAIN);
            }
        }
        return 0;
    }

    static const AVCodec* Find(VideoCodec format) {
        // Prefer software encoders. On Windows the default by ID can require
        // D3D12 surfaces, while Media Foundation accepts CPU-backed NV12.
        if (format == VideoCodec::H264) {
            for (auto name : {"libx264", "libopenh264", "h264_mf"})
                if (auto c = avcodec_find_encoder_by_name(name)) return c;
            return avcodec_find_encoder(AV_CODEC_ID_H264);
        }
        if (format == VideoCodec::H265) {
            for (auto name : {"libx265", "hevc_mf"})
                if (auto c = avcodec_find_encoder_by_name(name)) return c;
            return avcodec_find_encoder(AV_CODEC_ID_HEVC);
        }
        return nullptr;
    }

    int Open(int width, int height, bool try_hardware = true) {
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) return AVERROR(ENOMEM);
        ctx->width = width;
        ctx->height = height;
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->time_base = microseconds;
        ctx->framerate = {config.fps, 1};
        ctx->bit_rate = config.bitrate;
        ctx->gop_size = config.gop_size;
        ctx->max_b_frames = 0;
        const std::string_view name = codec->name;
        const bool mf = name == "h264_mf" || name == "hevc_mf";
        if (name == "libx264" || name == "libx265") {
            av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
            av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        } else if (name == "libopenh264") {
            ctx->profile = AV_PROFILE_H264_MAIN;
            // OpenH264 requires frame skipping to enforce a live bitrate target.
            av_opt_set_int(ctx->priv_data, "allow_skip_frames", 1, 0);
        } else if (mf) {
            ctx->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set_int(ctx->priv_data, "hw_encoding", try_hardware, 0);
        }
        int ret = avcodec_open2(ctx, codec, nullptr);
        if (ret < 0) {
            avcodec_free_context(&ctx);
            if (mf && try_hardware) return Open(width, height, false);
        }
        return ret;
    }

    // Use FFmpeg-owned, padded planes for both swscale and the encoder.
    int Prepare(AVFrame* dst, AVPixelFormat format) {
        if (dst->format == format && dst->buf[0]) return av_frame_make_writable(dst);
        av_frame_unref(dst);
        dst->format = format;
        dst->width = ctx->width;
        dst->height = ctx->height;
        return av_frame_get_buffer(dst, 0);
    }

    int Process(const MediaPacketPtr& input, Packets& packets) override {
        return Invoke([&] { return Encode(input, packets); });
    }

    int Drain(Packets& packets) override {
        return Invoke([&] { return FFmpegEncoder::Drain(packets); });
    }

    int Encode(const MediaPacketPtr& input, Packets& packets) {
        if (!input || input->type != MediaType::VIDEO || !input->payload)
            return AVERROR(EINVAL);
        auto info = std::get_if<VideoFrameParams>(&input->params);
        if (!info) return AVERROR(EINVAL);
        const int w = info->width, h = info->height;
        const auto fmt = Format(info->format);
        if (fmt == AV_PIX_FMT_NONE || w <= 0 || h <= 0 || w % 2 || h % 2)
            return AVERROR(EINVAL);
        const int size = av_image_get_buffer_size(fmt, w, h, 1);
        if (size < 0 || input->payload->size() != static_cast<size_t>(size))
            return AVERROR(EINVAL);
        if (!ctx) {
            int ret = Open(w, h);
            if (ret < 0) return ret;
        }
        if (w != ctx->width || h != ctx->height) return AVERROR(EINVAL);

        int ret = Prepare(frame, ctx->pix_fmt);
        if (ret < 0) return ret;
        AVFrame* raw = frame;
        if (fmt != ctx->pix_fmt) {
            ret = Prepare(source, fmt);
            if (ret < 0) return ret;
            raw = source;
        }
        uint8_t* planes[4]{};
        int strides[4]{};
        ret = av_image_fill_arrays(planes, strides, input->payload->data(), fmt, w, h, 1);
        if (ret < 0) return ret;
        av_image_copy2(raw->data, raw->linesize, planes, strides, fmt, w, h);
        if (raw != frame) {
            scale = sws_getCachedContext(scale, w, h, fmt, w, h, ctx->pix_fmt,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!scale) return AVERROR(ENOMEM);
            ret = sws_scale(scale, raw->data, raw->linesize, 0, h, frame->data, frame->linesize);
            if (ret < 0) return ret;
        }
        const auto pts = info->pts_us == kNoPts ? next_pts : info->pts_us;
        frame->pts = av_rescale_q(pts, microseconds, ctx->time_base);
        next_pts = av_add_stable(microseconds, pts, {1, config.fps}, 1);
        return Send(frame, packets);
    }

    MediaParams EncodedParams() const override {
        return VideoEncodedParams{config.codec, packet->pts, packet->dts,
                                  (packet->flags & AV_PKT_FLAG_KEY) != 0};
    }
};

FFmpegVideoEncodeNode::FFmpegVideoEncodeNode() : FFmpegCodecNode("FFmpegVideoEncodeNode") {}

int FFmpegVideoEncodeNode::Init(const Config& config) {
    return InitCodec(std::make_unique<VideoEncoder>(config));
}

} // namespace iris::media_graph
