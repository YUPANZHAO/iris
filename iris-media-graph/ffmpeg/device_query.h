#pragma once

#include "media_types.h"
#include <vector>

namespace iris::media_graph {

struct MediaDeviceInfo {
    std::string id;
    std::string name;
    std::string backend;
    MediaType kind = MediaType::UNKNOW;
    bool isDefault = false;
};

struct MediaDeviceCatalog {
    std::vector<MediaDeviceInfo> devices;
    std::string error;

    bool ok() const noexcept { return error.empty(); }
};

// Enumerates the platform capture devices available to the FFmpeg backend.
MediaDeviceCatalog queryMediaDevices(MediaType kind);

} // namespace iris::media_graph
