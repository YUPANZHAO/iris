#include "ffmpeg_capture_node.h"

#include <atomic>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace iris::media_graph {

struct FFmpegCaptureNode::Session {
    struct Converter;
    struct Decoder;
    struct Input;

    static AVSampleFormat NativeFormat(AudioSampleFormat format);
    static AVPixelFormat NativeFormat(VideoPixelFormat format);
    static int CopyFrame(const AVFrame& frame, int64_t pts_us, MediaPacket& out,
                         const Config& config);
    static bool Valid(const Config& config);

    Config config;
    std::thread worker;
    MediaPortPtr audio_port;
    MediaPortPtr video_port;
    std::atomic<bool> stopped{false};
    std::atomic<int> error{0};
    bool started = false;
    std::promise<int> startup;
    std::promise<void> completion;
    std::shared_future<void> finished = completion.get_future().share();

    bool Running() const {
        return finished.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    }

    int Capture();
    void Execute() {
        int ret;
        try {
            ret = Capture();
        } catch (const std::bad_alloc&) {
            ret = AVERROR(ENOMEM);
        } catch (...) {
            ret = AVERROR_EXTERNAL;
        }
        error = ret;
        completion.set_value();
        if (!started) startup.set_value(ret < 0 ? ret : AVERROR_EXIT);
    }
};

AVSampleFormat FFmpegCaptureNode::Session::NativeFormat(AudioSampleFormat format) {
    switch (format) {
    case AudioSampleFormat::S16:  return AV_SAMPLE_FMT_S16;
    case AudioSampleFormat::S32:  return AV_SAMPLE_FMT_S32;
    }
    return AV_SAMPLE_FMT_NONE;
}

AVPixelFormat FFmpegCaptureNode::Session::NativeFormat(VideoPixelFormat format) {
    switch (format) {
    case VideoPixelFormat::YUV420P: return AV_PIX_FMT_YUV420P;
    case VideoPixelFormat::NV12:    return AV_PIX_FMT_NV12;
    case VideoPixelFormat::RGB24:   return AV_PIX_FMT_RGB24;
    }
    return AV_PIX_FMT_NONE;
}

struct FFmpegCaptureNode::Session::Converter {
    const Config& config;
    SwsContext* scale = nullptr;
    SwrContext* resample = nullptr;
    AVFrame* dst = av_frame_alloc();

    ~Converter() {
        av_frame_free(&dst);
        sws_freeContext(scale);
        swr_free(&resample);
    }

    static void NormalizeJpegFormat(AVFrame& src) {
        // The deprecated YUVJ layouts are ordinary planar YUV with full range.
        switch (src.format) {
        case AV_PIX_FMT_YUVJ420P: src.format = AV_PIX_FMT_YUV420P; break;
        case AV_PIX_FMT_YUVJ422P: src.format = AV_PIX_FMT_YUV422P; break;
        case AV_PIX_FMT_YUVJ444P: src.format = AV_PIX_FMT_YUV444P; break;
        case AV_PIX_FMT_YUVJ440P: src.format = AV_PIX_FMT_YUV440P; break;
        case AV_PIX_FMT_YUVJ411P: src.format = AV_PIX_FMT_YUV411P; break;
        default: return;
        }
        src.color_range = AVCOL_RANGE_JPEG;
    }

    int Convert(AVFrame& src, MediaType type, const AVFrame*& result) {
        result = &src;
        const bool video = type == MediaType::VIDEO;
        if (video) NormalizeJpegFormat(src);
        const int format = video ? int(NativeFormat(config.video_format))
                                 : int(NativeFormat(config.audio_format));
        const bool reduce_range = video && src.color_range == AVCOL_RANGE_JPEG &&
                                  format != AV_PIX_FMT_RGB24;
        if (src.format == format && !reduce_range) return 0;
        if (!dst) return AVERROR(ENOMEM);
        av_frame_unref(dst);
        dst->format = format;
        result = dst;
        if (video) {
            dst->width = src.width;
            dst->height = src.height;
            // MJPEG cameras deliver full-range YUV. Preserve the input range
            // metadata and normalize YUV output for the encoder and renderer.
            dst->color_range = format == AV_PIX_FMT_RGB24 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
            if (!scale) scale = sws_alloc_context();
            if (!scale) return AVERROR(ENOMEM);
            return sws_scale_frame(scale, dst, &src);
        }

        dst->sample_rate = src.sample_rate;
        int ret = av_channel_layout_copy(&dst->ch_layout, &src.ch_layout);
        if (ret < 0) return ret;
        if (!resample) resample = swr_alloc();
        if (!resample) return AVERROR(ENOMEM);
        ret = swr_convert_frame(resample, dst, &src);
        if (ret == AVERROR_INPUT_CHANGED || ret == AVERROR_OUTPUT_CHANGED ||
            ret == (AVERROR_INPUT_CHANGED | AVERROR_OUTPUT_CHANGED)) {
            swr_close(resample);
            ret = swr_convert_frame(resample, dst, &src);
        }
        return ret;
    }
};

int FFmpegCaptureNode::Session::CopyFrame(const AVFrame& f, int64_t pts_us,
                                          MediaPacket& out, const Config& config) {
    std::vector<uint8_t> bytes;
    if (out.type == MediaType::VIDEO) {
        auto fmt = static_cast<AVPixelFormat>(f.format);
        int size = av_image_get_buffer_size(fmt, f.width, f.height, 1);
        if (size < 0) return size;
        bytes.resize(size);
        int ret = av_image_copy_to_buffer(bytes.data(), size, f.data, f.linesize,
                                          fmt, f.width, f.height, 1);
        if (ret < 0) return ret;
        out.params = VideoFrameParams{config.video_format, f.width, f.height, pts_us};
    } else {
        auto fmt = static_cast<AVSampleFormat>(f.format);
        int channels = f.ch_layout.nb_channels;
        int stride;
        int size = av_samples_get_buffer_size(&stride, channels, f.nb_samples, fmt, 1);
        if (size < 0) return size;
        bool planar = av_sample_fmt_is_planar(fmt) != 0;
        bytes.resize(size);
        for (int i = 0; i < (planar ? channels : 1); ++i)
            std::copy_n(f.extended_data[i], stride, bytes.data() + i * stride);
        out.params = AudioFrameParams{config.audio_format, f.sample_rate,
                                      channels, f.nb_samples, planar, pts_us};
    }
    out.payload = std::make_shared<MediaBuffer>(std::move(bytes));
    return 0;
}

struct FFmpegCaptureNode::Session::Decoder {
    MediaType type;
    MediaPortPtr output;
    Converter& converter;
    AVCodecContext* ctx = nullptr;
    int index = -1;

    ~Decoder() { avcodec_free_context(&ctx); }

    int Open(AVFormatContext* input, AVMediaType kind) {
        const AVCodec* codec = nullptr;
        index = av_find_best_stream(input, kind, -1, -1, &codec, 0);
        if (index == AVERROR_STREAM_NOT_FOUND) return 0;
        if (index < 0) return index;
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) return AVERROR(ENOMEM);
        auto stream = input->streams[index];
        int ret = avcodec_parameters_to_context(ctx, stream->codecpar);
        if (ret < 0) return ret;
        ctx->pkt_timebase = stream->time_base;
        return avcodec_open2(ctx, codec, nullptr);
    }

    int Decode(AVPacket* packet, AVFrame* frame, const std::atomic<bool>& stopped) {
        if (!ctx || stopped) return 0;
        int ret = avcodec_send_packet(ctx, packet);
        if (ret < 0) return ret;
        while (!stopped) {
            ret = avcodec_receive_frame(ctx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) return 0;
            if (ret < 0) return ret;
            auto out = std::make_shared<MediaPacket>();
            out->type = type;
            int64_t pts_us = kNoPts;
            if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                pts_us = av_rescale_q(frame->best_effort_timestamp,
                                           ctx->pkt_timebase, AVRational{1, AV_TIME_BASE});
            const AVFrame* converted;
            ret = converter.Convert(*frame, type, converted);
            if (ret < 0) return ret;
            ret = CopyFrame(*converted, pts_us, *out, converter.config);
            av_frame_unref(frame);
            if (ret < 0) return ret;
            output->PushPacket(std::move(out));
        }
        return 0;
    }
};

struct FFmpegCaptureNode::Session::Input {
    AVDictionary* options = nullptr;
    AVFormatContext* format = avformat_alloc_context();
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();

    int Open(const Config& config) {
        auto device = av_find_input_format(config.backend.c_str());
        if (!device) return AVERROR_DEMUXER_NOT_FOUND;

        std::string url;
        if (!config.video_device.empty()) url = "video=" + config.video_device;
        if (!config.audio_device.empty()) {
            if (!url.empty()) url += ":";
            url += "audio=" + config.audio_device;
        }

        if (config.backend != "dshow") {
            url = config.video_device.empty() ? config.audio_device : config.video_device;
        }

        if (config.width) {
            auto size = std::to_string(config.width) + "x" + std::to_string(config.height);
            int ret = av_dict_set(&options, "video_size", size.c_str(), 0);
            if (ret < 0) return ret;
        }
        const std::pair<const char*, int> settings[] = {
            {"framerate", config.fps},
            // DirectShow otherwise commonly delivers half a second of PCM at once.
            {"audio_buffer_size", config.audio_device.empty() || config.backend != "dshow" ? 0 : 20},
            {"sample_rate", config.sample_rate},
            {"channels", config.channels},
            {"sample_size", config.bits_per_sample},
        };
        for (const auto& [name, value] : settings) {
            if (!value) continue;
            int ret = av_dict_set_int(&options, name, value, 0);
            if (ret < 0) return ret;
        }

        int ret = avformat_open_input(&format, url.c_str(), device, &options);
        if (ret < 0) return ret;
        if (av_dict_count(options)) return AVERROR_OPTION_NOT_FOUND;
        // DirectShow normally supplies complete stream parameters at open.
        // Avoid replaying a burst of buffered audio after live stream probing.
        bool probe = !format->nb_streams;
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const auto* p = format->streams[i]->codecpar;
            if (p->codec_id == AV_CODEC_ID_NONE ||
                (p->codec_type == AVMEDIA_TYPE_VIDEO && (!p->width || !p->height)) ||
                (p->codec_type == AVMEDIA_TYPE_AUDIO && (!p->sample_rate || !p->ch_layout.nb_channels)))
                probe = true;
        }
        if (!probe) return 0;
        return avformat_find_stream_info(format, nullptr);
    }

    ~Input() {
        av_dict_free(&options);
        av_packet_free(&packet);
        av_frame_free(&frame);
        avformat_close_input(&format);
    }
};

bool FFmpegCaptureNode::Session::Valid(const Config& c) {
    if (c.video_device.empty() && c.audio_device.empty()) return false;
    if (c.width < 0 || c.height < 0 || c.fps < 0 || (c.width == 0) != (c.height == 0))
        return false;
    if (c.sample_rate < 0 || c.channels < 0 || c.bits_per_sample < 0) return false;
    if (c.video_device.empty() && (c.width || c.fps)) return false;
    if (c.audio_device.empty() && (c.sample_rate || c.channels || c.bits_per_sample)) return false;
    return NativeFormat(c.audio_format) != AV_SAMPLE_FMT_NONE &&
           NativeFormat(c.video_format) != AV_PIX_FMT_NONE;
}

FFmpegCaptureNode::FFmpegCaptureNode() : MediaNode("FFmpegCaptureNode") {
    AddPort(std::make_shared<MediaPort>("audio"));
    AddPort(std::make_shared<MediaPort>("video"));
}

FFmpegCaptureNode::~FFmpegCaptureNode() {
    Stop();
    // The last owner may be released in a callback. The worker owns its session.
    if (session_ && session_->worker.joinable()) session_->worker.detach();
}

int FFmpegCaptureNode::Run(const Config& config) {
    if (!Session::Valid(config)) return AVERROR(EINVAL);
    auto session = std::make_shared<Session>();
    session->config = config;
    auto ready = session->startup.get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_ && session_->Running()) return AVERROR(EBUSY);
        if (session_ && session_->worker.joinable()) session_->worker.join();
        session->audio_port = port("audio");
        session->video_port = port("video");
        try {
            session->worker = std::thread(&Session::Execute, session);
        } catch (const std::system_error&) {
            return AVERROR(EAGAIN);
        }
        session_ = session;
    }
    return ready.get();
}

void FFmpegCaptureNode::Stop() {
    std::shared_ptr<Session> current;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!session_ || !session_->worker.joinable()) return;
        current = session_;
        current->stopped = true;
        if (current->worker.get_id() == std::this_thread::get_id()) return;
    }
    // Do not hold the lifecycle lock while downstream callbacks are running.
    current->finished.wait();
    std::lock_guard<std::mutex> lock(mutex_);
    if (current == session_ && current->worker.joinable()) current->worker.join();
}

bool FFmpegCaptureNode::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ && session_->Running();
}

int FFmpegCaptureNode::last_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->error.load() : 0;
}

int FFmpegCaptureNode::Session::Capture() {
    static const bool registered = (avdevice_register_all(), true);
    Input in;
    if (!in.format || !in.frame || !in.packet) return AVERROR(ENOMEM);
    in.format->interrupt_callback = {[](void* p) -> int {
        return static_cast<Session*>(p)->stopped.load();
    }, this};
    int ret = in.Open(config);
    if (ret < 0 || stopped) return stopped ? 0 : ret;

    Converter converter{config};
    Decoder audio{MediaType::AUDIO, audio_port, converter};
    Decoder video{MediaType::VIDEO, video_port, converter};
    ret = audio.Open(in.format, AVMEDIA_TYPE_AUDIO);
    if (ret < 0) return ret;
    ret = video.Open(in.format, AVMEDIA_TYPE_VIDEO);
    if (ret < 0) return ret;
    if (!audio.ctx && !video.ctx) return AVERROR_STREAM_NOT_FOUND;

    // DirectShow may queue microphone data while starting the camera. Only
    // discard audio already waiting before Run returns, never wait for video.
    bool have_packet = false;
    if (audio.ctx && video.ctx && std::string_view(in.format->iformat->name) == "dshow") {
        in.format->flags |= AVFMT_FLAG_NONBLOCK;
        while (!stopped) {
            ret = av_read_frame(in.format, in.packet);
            if (ret == AVERROR(EAGAIN)) break;
            if (ret < 0) return ret;
            if (in.packet->stream_index != audio.index) {
                have_packet = true;
                break;
            }
            av_packet_unref(in.packet);
        }
        in.format->flags &= ~AVFMT_FLAG_NONBLOCK;
    }

    started = true;
    startup.set_value(0);
    const auto start = std::chrono::steady_clock::now();
    while (!stopped) {
        ret = have_packet ? 0 : av_read_frame(in.format, in.packet);
        have_packet = false;
        if (ret == AVERROR(EAGAIN)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (stopped) return 0;
        if (ret == AVERROR_EOF) {
            ret = audio.Decode(nullptr, in.frame, stopped);
            return ret < 0 ? ret : video.Decode(nullptr, in.frame, stopped);
        }
        if (ret < 0) return ret;
        if (config.backend == "lavfi" && in.packet->pts != AV_NOPTS_VALUE) {
            const auto stream = in.format->streams[in.packet->stream_index];
            const auto us = av_rescale_q(in.packet->pts, stream->time_base, AVRational{1, AV_TIME_BASE});
            while (!stopped && std::chrono::steady_clock::now() - start < std::chrono::microseconds(us))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (auto decoder : {&audio, &video}) {
            if (in.packet->stream_index == decoder->index) {
                ret = decoder->Decode(in.packet, in.frame, stopped);
                if (ret < 0) return ret;
            }
        }
        av_packet_unref(in.packet);
    }
    return 0;
}

} // namespace iris::media_graph
