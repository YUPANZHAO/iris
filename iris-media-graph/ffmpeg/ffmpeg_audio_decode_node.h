#pragma once

#include "ffmpeg_codec_node.h"

namespace iris::media_graph {

class FFmpegAudioDecodeNode final : public FFmpegCodecNode {
public:
    struct Config {
        AudioCodec codec = AudioCodec::PCMA;
        AudioSampleFormat audio_format = AudioSampleFormat::S16;
    };

    FFmpegAudioDecodeNode();
    // Decodes matching G.711 or Opus packets into interleaved PCM at the stream rate.
    int Init(const Config& config);

private:
    struct AudioDecoder;
};

} // namespace iris::media_graph
