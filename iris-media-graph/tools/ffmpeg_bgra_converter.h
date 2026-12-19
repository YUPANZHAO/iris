#pragma once

#include "media_memory.h"

struct SwsContext;

namespace iris::media_graph {

// Reuse one converter on a rendering thread. Output is tightly packed BGRA.
class FFmpegBgraConverter {
public:
    FFmpegBgraConverter() = default;
    ~FFmpegBgraConverter();
    FFmpegBgraConverter(const FFmpegBgraConverter&) = delete;
    FFmpegBgraConverter& operator=(const FFmpegBgraConverter&) = delete;

    int Convert(const MediaPacket& packet, std::vector<uint8_t>& pixels);

private:
    SwsContext* scale = nullptr;
    std::vector<uint8_t> source;
};

} // namespace iris::media_graph
