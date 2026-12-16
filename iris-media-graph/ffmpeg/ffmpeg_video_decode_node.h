#pragma once

#include "ffmpeg_codec_node.h"

namespace iris::media_graph {

class FFmpegVideoDecodeNode final : public FFmpegCodecNode {
public:
    struct Config {
        VideoCodec codec = VideoCodec::H264;
        VideoPixelFormat video_format = VideoPixelFormat::YUV420P;
    };

    FFmpegVideoDecodeNode();
    // Accepts one encoded access unit per packet. Other codecs are discarded.
    int Init(const Config& config);

private:
    struct VideoDecoder;
};

} // namespace iris::media_graph
