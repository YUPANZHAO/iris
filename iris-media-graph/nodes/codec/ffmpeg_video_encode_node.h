#pragma once

#include "ffmpeg_codec_node.h"

namespace iris::media_graph {

class FFmpegVideoEncodeNode final : public FFmpegCodecNode {
public:
    struct Config {
        VideoCodec codec = VideoCodec::H264;
        int bitrate = 2'000'000; // bits per second
        int fps = 30;
        int gop_size = 60;
    };

    FFmpegVideoEncodeNode();
    // The first raw frame sets the even width and height until Clear().
    int Init(const Config& config);

private:
    struct VideoEncoder;
};

} // namespace iris::media_graph
