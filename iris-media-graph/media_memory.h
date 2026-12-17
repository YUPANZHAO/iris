#pragma once

#include <algorithm>
#include <memory>
#include <variant>
#include <vector>

#include "media_types.h"

namespace iris::media_graph {

class MediaBuffer {
public:
    explicit MediaBuffer(const uint8_t* data, size_t size) : data_(size) {
        if (size) std::copy_n(data, size, data_.begin());
    }
    explicit MediaBuffer(std::vector<uint8_t> data) : data_(std::move(data)) {}

    const uint8_t* data() const { return data_.data(); }
    size_t size() const { return data_.size(); }

private:
    std::vector<uint8_t> data_;
};

using MediaBufferPtr = std::shared_ptr<MediaBuffer>; 

using MediaParams = std::variant<AudioEncodedParams, VideoEncodedParams, AudioFrameParams,
                                 VideoFrameParams, RtpPayloadParams, DatagramParams>;

struct MediaPacket {
    MediaType       type;
    MediaParams     params;
    MediaBufferPtr  payload;
};

using MediaPacketPtr = std::shared_ptr<MediaPacket>;

} // namespace iris::media_graph
