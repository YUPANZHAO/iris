#pragma once

#include "sdp/sdp_types.h"

namespace iris::media::sdp {

class SdpNegotiator {
public:
    SdpNegotiationResult createOffer(
        const SdpSessionDescription& local) const;
    SdpNegotiationResult createAnswer(
        const SdpSessionDescription& local,
        const SdpSessionDescription& remoteOffer) const;
    SdpNegotiationResult applyRemoteAnswer(
        const SdpSessionDescription& local,
        const SdpSessionDescription& remoteAnswer) const;
};

} // namespace iris::media::sdp
