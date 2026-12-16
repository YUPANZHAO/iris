#pragma once

#include <types>

namespace iris::media_graph {

enum class MediaType {
    UNKNOW,
    AUDIO,
    VIDEO,
};

enum class AudioCodec {
    UNKNOW,
    PCMA,
};

enum class VideoCodec {
    UNKNOW,
    H264,
};

struct AudioEncodedParams {
    AudioCodec codec;
};

struct VideoEncodedParams {
    VideoCodec codec;
};

} // namespace iris::media_graph