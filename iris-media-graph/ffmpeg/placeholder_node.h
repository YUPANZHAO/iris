#pragma once

#include "media_graph.h"
#include <thread>

namespace iris::media_graph {

// One independently paced source per instance. The audio and video ports
// match FFmpegCaptureNode. Each Run starts a new timeline at zero.
class PlaceholderNode final : public MediaNode {
public:
    PlaceholderNode();
    ~PlaceholderNode() override;

    // Interleaved or planar silence, with the requested PCM frame size.
    int Run(AudioFrameParams audio);
    // YUV420P black background with an optional centered label.
    int Run(VideoFrameParams video, int fps, const std::string& label = {});
    void Stop();
    bool running() const;

private:
    struct Worker;
    int Start(MediaPacket frame, int64_t duration, int64_t rate);
    mutable std::mutex mutex_;
    std::shared_ptr<Worker> worker_;
};

} // namespace iris::media_graph
