#pragma once

#include "ffmpeg_codec_node.h"

namespace iris::media_graph {

class FFmpegAudioEncodeNode final : public FFmpegCodecNode {
public:
    struct Config {
        AudioCodec codec = AudioCodec::PCMA;
        int sample_rate = 8000;
        int channels = 1;
        int bitrate = 64000;
    };

    FFmpegAudioEncodeNode();
    // Converts S16/S32 PCM to the configured G.711 or Opus sample rate and channels.
    int Init(const Config& config);

private:
    struct AudioEncoder;
};

using FFmpagAudioEncodeNode = FFmpegAudioEncodeNode;

} // namespace iris::media_graph
