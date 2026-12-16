#pragma once

#include <memory>

#include "media_types.h"

namespace iris::media_graph {

class MediaBuffer {
public: 
    explicit MediaBuffer(const uint8_t* data, size_t size) {
        data_ = (uint8_t*) malloc(size);
        size_ = size;
        memcpy(data_, data, size);
    }
    
    ~MediaBuffer() {
        delete data_;
    }

    const uint8_t*  data() const { return data_; }
    size_t          size() const { return size_; }

private:
    uint8_t*    data_;
    size_t      size_;
};

using MediaBufferPtr = std::shared_ptr<MediaBuffer>; 

using MediaParams = std::variant<AudioEncodedParams, VideoEncodedParams>;

struct MediaPacket {
    MediaType       type;
    MediaParams     params;
    MediaBufferPtr  payload;
};

using MediaPacketPtr = std::shared_ptr<MediaPacket>;

} // namespace iris::media_graph