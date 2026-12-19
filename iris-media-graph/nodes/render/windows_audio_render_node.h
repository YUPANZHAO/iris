#pragma once

#include "media_graph.h"

namespace iris::media_graph {

// "in" accepts mono or stereo S16/S32 PCM, packed or planar.
class WindowsAudioRenderNode final : public MediaNode {
public:
    WindowsAudioRenderNode();
    ~WindowsAudioRenderNode() override;
    WindowsAudioRenderNode(const WindowsAudioRenderNode&) = delete;
    WindowsAudioRenderNode& operator=(const WindowsAudioRenderNode&) = delete;

    // Open the default Windows output device on the first audio frame.
    int Init(bool muted = false);
    void Clear();
    bool running() const;
    int last_error() const;
    uint64_t samples_written() const;
    uint64_t samples_dropped() const;

private:
    struct InputPort;
    std::shared_ptr<InputPort> input_;
};

} // namespace iris::media_graph
