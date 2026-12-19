#pragma once

#include "media_graph.h"
#include <functional>
#include <utility>

namespace iris::media_graph {

// A synchronous packet sink. Retain the port for as long as its link is needed.
class CallbackPort final : public MediaPort {
public:
    using Handler = std::function<void(MediaPacketPtr)>;

    explicit CallbackPort(Handler handler) : handler_(std::move(handler)) {}

private:
    void OnPacket(MediaPacketPtr packet) override {
        if (packet && packet->payload && handler_) handler_(std::move(packet));
    }
    Handler handler_;
};

} // namespace iris::media_graph
