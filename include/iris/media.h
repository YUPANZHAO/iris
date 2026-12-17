#pragma once

#include "iris/types.h"
#include "ffmpeg/device_query.h"
#include "media_memory.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace iris::media {

struct Status {
    bool ok = true;
    int code = 0;
    std::string message;

    static Status failure(std::string message, int code = -1) {
        return Status{false, code, std::move(message)};
    }
};

} // namespace iris::media

namespace iris {

using namespace iris::media_graph;
using MediaKind = iris::media_graph::MediaType;

enum class VideoFrameKind {
    Remote,
    LocalPreview,
};

struct MediaRuntimeConfig {
    bool audioEnabled = true;
    bool videoEnabled = true;
    std::string mediaAddress = "auto";
    std::string audioInput = "auto";
    std::string videoInput = "auto";
    std::vector<RtpPayloadFormat> codecPreferences;
    int audioBitrateKbps = 64;
    int videoBitrateKbps = 800;
    int videoWidth = 640;
    int videoHeight = 360;
    int videoFps = 15;
};

struct MediaStats {
    std::uint64_t packetsSent = 0;
    std::uint64_t sendErrors = 0;
    std::uint64_t packetsReceived = 0;
    std::uint64_t packetsLost = 0;
    std::uint64_t bytesSent = 0;
    std::uint64_t bytesReceived = 0;
    std::uint64_t audioFramesDecoded = 0;
    std::uint64_t videoFramesDecoded = 0;
    std::uint32_t roundTripTimeMs = 0;
    std::uint32_t jitterMs = 0;
    std::uint32_t estimatedSendBitrateKbps = 0;
    std::uint32_t estimatedReceiveBitrateKbps = 0;
};

// Packets carry interleaved PCM or raw video. Copy the shared payload to retain it.
using AudioFrameCallback = std::function<void(const CallId&, const MediaPacket&)>;
using VideoFrameCallback = std::function<void(const CallId&, VideoFrameKind,
                                               const MediaPacket&)>;

} // namespace iris

