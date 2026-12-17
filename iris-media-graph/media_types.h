#pragma once

#include <cstdint>

namespace iris::media_graph {

enum class MediaType {
    UNKNOW,
    AUDIO,
    VIDEO,
    RTP_PAYLOAD,
    RTP,
    RTCP,
};

// One application-defined RTP payload, with timestamp already in RTP ticks.
struct RtpPayloadParams {
    uint32_t timestamp;
    bool marker = false;
    uint16_t sequence = 0; // Set on receive.
};

// A complete wire packet. MediaType distinguishes RTP from RTCP.
struct DatagramParams {};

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
    PCMU,
};

enum class VideoCodec {
    UNKNOW,
    H264,
    H265,
};

struct AudioEncodedParams {
    AudioCodec codec;
    int sample_rate = 8000;
    int channels = 1;
    int64_t pts_us = kNoPts;
};

struct VideoEncodedParams {
    VideoCodec codec;
    int64_t pts_us = kNoPts;
    int64_t dts_us = kNoPts;
    bool key_frame = false;
};

} // namespace iris::media_graph
