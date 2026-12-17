#pragma once

#include "transport/io_transport_graph.h"
#include "transport/rtp_engine_graph.h"

#include <atomic>
#include <chrono>
#include <thread>

namespace iris::media_graph {

// One instance per demo run. Each track has its own RTP and RTCP socket pairs.
class RtpLoopback {
    struct Receiver : MediaPort {
        std::atomic<uint64_t> packets{0};

        void OnPacket(MediaPacketPtr packet) override {
            MediaPort::OnPacket(std::move(packet));
            ++packets;
        }
    };

public:
    struct Track {
        NodeId sender;
        std::shared_ptr<Receiver> receiver = std::make_shared<Receiver>();
    };

    Track video, audio;

    bool Connect(Track& track, const MediaPortPtr& encoded, const MediaPortPtr& decoder,
                 uint32_t ssrc, int payload_type, int clock_rate,
                 RtpEngineGraph::Codec codec, int channels = 1) {
        if (!rtp_.RegisterPayloadType(payload_type, codec, channels)) return false;
        auto tx = rtp_.RequestSendPorts({ssrc, payload_type, 1200, 512, clock_rate});
        auto rx = rtp_.RequestReceivePorts({ssrc, payload_type, ssrc + 1, clock_rate});
        auto media = Pair(MediaType::RTP);
        auto control = Pair(MediaType::RTCP);
        if (!tx || !rx || !media || !control) return false;

        track.sender = media->first.id;
        tx->rtp_out->Link(media->first.send_in);
        media->second.receive_out->Link(track.receiver);
        track.receiver->Link(rx->rtp_in);
        rx->media_out->Link(decoder);

        tx->rtcp_out->Link(control->first.send_in);
        control->second.receive_out->Link(rx->rtcp_in);
        rx->rtcp_out->Link(control->second.send_in);
        control->first.receive_out->Link(tx->rtcp_in);
        encoded->Link(tx->media_in);
        return true;
    }

    void Process() { rtp_.Process(); }

    void Drain() {
        // A completed send may still be waiting for its receive callback.
        // Bound shutdown if a loopback datagram was lost.
        using namespace std::chrono_literals;
        const auto deadline = std::chrono::steady_clock::now() + 250ms;
        while ((!Drained(video) || !Drained(audio)) && std::chrono::steady_clock::now() < deadline) {
            Process();
            std::this_thread::sleep_for(2ms);
        }
    }

private:
    using Ports = IOTransportGraph::UdpPorts;

    std::optional<std::pair<Ports, Ports>> Pair(MediaType type) {
        const UdpEndpoint local{"127.0.0.1", 0};
        auto a = io_.RequestUdpPorts({local, {}, type});
        if (!a) return {};
        auto b = io_.RequestUdpPorts({local, a->local, type});
        if (!b || !io_.SetRemote(a->id, b->local)) return {};
        return std::make_pair(*a, *b);
    }

    bool Drained(const Track& track) {
        auto stats = io_.GetSendStats(track.sender);
        return !stats || (!stats->queued_packets && track.receiver->packets >= stats->sent_packets);
    }

    RtpEngineGraph rtp_;
    // Destroy I/O first to join callbacks before releasing the RTP graph.
    IOTransportGraph io_;
};

} // namespace iris::media_graph
