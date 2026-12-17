#pragma once

#include "media_graph.h"

namespace iris::media_graph {

// Optional downstream adapter for a negotiated payload type. Link media_out
// to "in" and "out" to an encoded-media consumer. PTS starts at zero.
class RtpDepacketizeNode final : public MediaNode {
public:
    explicit RtpDepacketizeNode(VideoCodec codec);
    explicit RtpDepacketizeNode(AudioCodec codec, int clock_rate = 8000, int channels = 1);

private:
    struct Input;
    explicit RtpDepacketizeNode(std::shared_ptr<Input> input);
};

} // namespace iris::media_graph
