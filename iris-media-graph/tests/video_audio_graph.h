#pragma once

#include "ffmpeg/ffmpeg_capture_node.h"
#include "ffmpeg/ffmpeg_audio_decode_node.h"
#include "ffmpeg/ffmpeg_audio_encode_node.h"
#include "ffmpeg/ffmpeg_video_decode_node.h"
#include "ffmpeg/ffmpeg_video_encode_node.h"
#include "render/windows_audio_render_node.h"
#include "render/windows_video_render_node.h"

#include <cerrno>
#include <chrono>
#include <thread>

namespace iris::media_graph {

class VideoAudioGraph : public MediaGraph {
public:
    struct Config {
        FFmpegCaptureNode::Config capture;
        FFmpegVideoEncodeNode::Config video;
        FFmpegAudioEncodeNode::Config audio;
        WindowsVideoRenderNode::Config window;
        bool mute_playback = false;
    };

    VideoAudioGraph() {
        capture_->port("video")->Link(video_encoder_->port("in"));
        video_encoder_->port("out")->Link(video_decoder_->port("in"));
        video_decoder_->port("out")->Link(video_render_->port("in"));

        capture_->port("audio")->Link(audio_encoder_->port("in"));
        audio_encoder_->port("out")->Link(audio_decoder_->port("in"));
        audio_decoder_->port("out")->Link(audio_render_->port("in"));
    }

    ~VideoAudioGraph() override { Stop(); }
    VideoAudioGraph(const VideoAudioGraph&) = delete;
    VideoAudioGraph& operator=(const VideoAudioGraph&) = delete;

    int Start(const Config& config) {
        if (started_) return -EBUSY;
        if (config.capture.video_device.empty() || config.capture.audio_device.empty())
            return -EINVAL;
        started_ = true;
        // Prepare both sinks and all codecs before capture can push a frame.
        int ret = video_render_->Init(config.window);
        if (!ret) ret = audio_render_->Init(config.mute_playback);
        if (!ret) ret = video_decoder_->Init({config.video.codec});
        if (!ret) ret = audio_decoder_->Init({config.audio.codec});
        if (!ret) ret = video_encoder_->Init(config.video);
        if (!ret) ret = audio_encoder_->Init(config.audio);
        if (!ret) ret = capture_->Run(config.capture);
        if (ret) Stop();
        return ret;
    }

    bool running() const {
        return started_ && capture_->running() && video_render_->running() && !last_error();
    }

    int last_error() const {
        for (int err : {capture_->last_error(), video_encoder_->last_error(),
                        audio_encoder_->last_error(), video_decoder_->last_error(),
                        audio_decoder_->last_error(), video_render_->last_error(),
                        audio_render_->last_error()})
            if (err) return err;
        return 0;
    }

    int Stop() {
        if (!started_) return 0;
        started_ = false;
        capture_->Stop();
        // Clear upstream first so buffered packets still reach their decoders.
        video_encoder_->Clear();
        audio_encoder_->Clear();
        video_decoder_->Clear();
        audio_decoder_->Clear();
        video_render_->Clear();
        audio_render_->Clear();
        return last_error();
    }

    uint64_t frames_rendered() const { return video_render_->frames_rendered(); }
    uint64_t samples_written() const { return audio_render_->samples_written(); }
    uint64_t samples_dropped() const { return audio_render_->samples_dropped(); }

    int Run(const Config& config, std::chrono::seconds duration = {}) {
        int ret = Start(config);
        if (ret) return ret;
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (running()) {
            if (duration.count() && std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return Stop();
    }

private:
    template<class T>
    std::shared_ptr<T> MakeNode() {
        auto instance = std::make_shared<T>();
        AddNode(instance);
        return instance;
    }

    bool started_ = false;
    const std::shared_ptr<FFmpegCaptureNode> capture_ = MakeNode<FFmpegCaptureNode>();
    const std::shared_ptr<FFmpegVideoEncodeNode> video_encoder_ = MakeNode<FFmpegVideoEncodeNode>();
    const std::shared_ptr<FFmpegVideoDecodeNode> video_decoder_ = MakeNode<FFmpegVideoDecodeNode>();
    const std::shared_ptr<WindowsVideoRenderNode> video_render_ = MakeNode<WindowsVideoRenderNode>();
    const std::shared_ptr<FFmpegAudioEncodeNode> audio_encoder_ = MakeNode<FFmpegAudioEncodeNode>();
    const std::shared_ptr<FFmpegAudioDecodeNode> audio_decoder_ = MakeNode<FFmpegAudioDecodeNode>();
    const std::shared_ptr<WindowsAudioRenderNode> audio_render_ = MakeNode<WindowsAudioRenderNode>();
};

} // namespace iris::media_graph
