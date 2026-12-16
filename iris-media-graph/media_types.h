#pragma once

#include <cstdint>

namespace iris::media_graph {

enum class MediaType {
    UNKNOW,
    AUDIO,
    VIDEO,
};

inline constexpr int64_t kNoPts = INT64_MIN;

enum class AudioSampleFormat { S16, S32 };
enum class VideoPixelFormat { YUV420P, NV12, RGB24 };

// Planes are consecutive without padding.
struct AudioFrameParams {
    AudioSampleFormat format;
    int sample_rate;
    int channels;
    int samples_per_channel;
    bool planar;
    int64_t pts_us = kNoPts;
};

struct VideoFrameParams {
    VideoPixelFormat format;
    int width;
    int height;
    int64_t pts_us = kNoPts;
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
