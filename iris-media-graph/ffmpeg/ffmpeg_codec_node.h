#pragma once

#include "media_graph.h"

namespace iris::media_graph {

// Every codec node processes "in" synchronously and delivers packets on "out".
class FFmpegCodecNode : public MediaNode {
public:
    ~FFmpegCodecNode() override;
    FFmpegCodecNode(const FFmpegCodecNode&) = delete;
    FFmpegCodecNode& operator=(const FFmpegCodecNode&) = delete;

    // Stop upstream first. Clear drains pending output and permits another Init.
    int Clear();
    bool running() const;
    int last_error() const;

protected:
    struct Codec;
    struct Encoder;
    struct Decoder;
    explicit FFmpegCodecNode(const char* name);
    int InitCodec(std::unique_ptr<Codec> codec);

private:
    struct InputPort;
    std::shared_ptr<InputPort> input_;
};

} // namespace iris::media_graph
