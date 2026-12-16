#pragma once

#include "media_graph.h"

namespace iris::media_graph {

// "in" accepts tightly packed YUV420P, NV12 or RGB24 video.
class WindowsVideoRenderNode final : public MediaNode {
public:
    struct Config {
        std::wstring title = L"Iris Media Graph";
        int width = 960;
        int height = 540;
    };

    WindowsVideoRenderNode();
    ~WindowsVideoRenderNode() override;
    WindowsVideoRenderNode(const WindowsVideoRenderNode&) = delete;
    WindowsVideoRenderNode& operator=(const WindowsVideoRenderNode&) = delete;

    int Init(const Config& config);
    int Init() { return Init({}); }
    void Clear();
    bool running() const;
    int last_error() const;
    uint64_t frames_rendered() const;

private:
    struct InputPort;
    std::shared_ptr<InputPort> input_;
};

} // namespace iris::media_graph
