#pragma once

#include "graph/io_transport_graph.h"

#include <atomic>
#include <thread>
#include <unordered_map>

namespace iris::media_graph {

// One audio and one video track. Serialize configuration and lifecycle calls.
// Link "audio", "video" and "preview" to sinks for decoded and local frames.
class EndpointAVGraph final : public MediaGraph {
public:
    struct Config {
        std::string bind_address = "0.0.0.0";
        std::string audio_input = "auto";
        std::string video_input = "auto";
        std::string placeholder_label;
        int audio_bitrate_kbps = 64;
        int video_bitrate_kbps = 800;
        int video_width = 640;
        int video_height = 360;
        int video_fps = 15;
    };

    struct Endpoints {
        UdpEndpoint rtp, rtcp;
    };

    struct TrackConfig {
        MediaDirection direction = MediaDirection::SendRecv;
        RtpPayloadFormat format;
        Endpoints remote;
    };

    struct Stats {
        uint64_t packets_sent = 0, bytes_sent = 0, send_errors = 0;
        uint64_t packets_received = 0, bytes_received = 0;
        uint64_t audio_frames_decoded = 0, video_frames_decoded = 0;
    };

    explicit EndpointAVGraph(Config config);
    ~EndpointAVGraph() override;

    // Bind first to obtain the local ports. Connect each active track once
    // before Start, using the local direction and the peer's two endpoints.
    MediaStatus Bind(MediaType kind, Endpoints& local);
    MediaStatus Connect(MediaType kind, const TrackConfig& config);
    MediaStatus Start();
    void Suspend() noexcept;
    MediaStatus SetSending(MediaType kind, bool enabled);
    Stats GetStats() const;

private:
    struct Output;
    struct Track;
    struct Binding {
        IOTransportGraph::UdpPorts data, control;
        std::shared_ptr<Track> track;
    };

    std::shared_ptr<Output> output_;
    std::shared_ptr<IOTransportGraph> io_;
    std::unordered_map<MediaType, Binding> bindings_;
    std::atomic<bool> running_{false};
    std::thread timer_;
};

} // namespace iris::media_graph
