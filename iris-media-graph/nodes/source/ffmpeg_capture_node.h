#pragma once

#include "media_graph.h"
#include <mutex>

namespace iris::media_graph {

class FFmpegCaptureNode final : public MediaNode {
public:
    struct Config {
        // audio
        std::string audio_device;
        AudioSampleFormat audio_format = AudioSampleFormat::S16;
        int sample_rate = 0;
        int channels = 0;
        int bits_per_sample = 0;
        // video
        std::string video_device;
        VideoPixelFormat video_format = VideoPixelFormat::YUV420P;
        int width = 0;
        int height = 0;
        int fps = 0;
        // Other FFmpeg inputs take a single device URL without dshow prefixes.
        std::string backend = "dshow";
    };

    FFmpegCaptureNode();
    ~FFmpegCaptureNode() override;

    // Returns after initialization. Frames are delivered on the worker thread.
    int Run(const Config& config);
    // From a frame callback, only requests shutdown. Otherwise waits for exit.
    void Stop();
    bool running() const;
    int last_error() const;

private:
    struct Session;
    mutable std::mutex mutex_;
    std::shared_ptr<Session> session_;
};

} // namespace iris::media_graph
