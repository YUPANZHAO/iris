#include "ffmpeg_bgra_converter.h"

#include <cerrno>
#include <cstring>

extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace iris::media_graph {

FFmpegBgraConverter::~FFmpegBgraConverter() { sws_freeContext(scale); }

int FFmpegBgraConverter::Convert(const MediaPacket& packet, std::vector<uint8_t>& pixels) {
    if (packet.type != MediaType::VIDEO || !std::holds_alternative<VideoFrameParams>(packet.params))
        return -EINVAL;
    const auto& p = std::get<VideoFrameParams>(packet.params);
    AVPixelFormat format;
    switch (p.format) {
    case VideoPixelFormat::YUV420P: format = AV_PIX_FMT_YUV420P; break;
    case VideoPixelFormat::NV12:    format = AV_PIX_FMT_NV12; break;
    case VideoPixelFormat::RGB24:   format = AV_PIX_FMT_RGB24; break;
    default: return -EINVAL;
    }
    const int w = p.width, h = p.height;
    const int size = av_image_get_buffer_size(format, w, h, 1);
    if (size < 0 || !packet.payload || packet.payload->size() != static_cast<size_t>(size))
        return -EINVAL;
    const int target = av_image_get_buffer_size(AV_PIX_FMT_BGRA, w, h, 1);
    if (target < 0) return target;
    scale = sws_getCachedContext(scale, w, h, format, w, h, AV_PIX_FMT_BGRA,
                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!scale) return -ENOMEM;
    // Packed MediaBuffers have no SIMD padding at the end.
    source.resize(static_cast<size_t>(size) + 64);
    std::memcpy(source.data(), packet.payload->data(), size);
    uint8_t* planes[4]{};
    int strides[4]{};
    int ret = av_image_fill_arrays(planes, strides, source.data(), format, w, h, 1);
    if (ret < 0) return ret;
    pixels.resize(static_cast<size_t>(target) + 64);
    uint8_t* dst[4]{pixels.data()};
    int pitch[4]{4 * w};
    ret = sws_scale(scale, planes, strides, 0, h, dst, pitch);
    if (ret != h) return -EIO;
    pixels.resize(target);
    return 0;
}

} // namespace iris::media_graph
