#include "video_audio_graph.h"

#include <charconv>
#include <iostream>
#include <string_view>

extern "C" {
#include <libavdevice/avdevice.h>
}

using namespace iris::media_graph;

namespace {

struct Devices {
    std::vector<std::string> cameras, microphones;

    void List() {
        avdevice_register_all();
        auto* dshow = av_find_input_format("dshow");
        if (!dshow) return;
        AVDeviceInfoList* list = nullptr;
        if (avdevice_list_input_sources(dshow, nullptr, nullptr, &list) >= 0 && list) {
            for (int i = 0; i < list->nb_devices; ++i) {
                const auto* d = list->devices[i];
                for (int j = 0; j < d->nb_media_types; ++j) {
                    auto type = d->media_types[j];
                    if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) continue;
                    auto& devices = type == AVMEDIA_TYPE_VIDEO ? cameras : microphones;
                    std::cout << (type == AVMEDIA_TYPE_VIDEO ? "Camera " : "Microphone ")
                              << devices.size() << "  " << d->device_description << '\n';
                    devices.emplace_back(d->device_name);
                }
            }
        }
        avdevice_free_list_devices(&list);
    }
};

bool Select(std::string_view arg, const std::vector<std::string>& devices, std::string& name) {
    size_t index;
    auto end = arg.data() + arg.size();
    auto result = std::from_chars(arg.data(), end, index);
    if (result.ec != std::errc{} || result.ptr != end || index >= devices.size()) return false;
    name = devices[index];
    return true;
}

} // namespace

int main(int argc, char** argv) {
    Devices devices;
    devices.List();
    if (argc == 2 && std::string_view(argv[1]) == "--list") return 0;
    const bool test = argc > 1 && std::string_view(argv[1]) == "--test";
    if (test) {
        ++argv;
        --argc;
    }
    VideoAudioGraph::Config config;
    const std::string_view codec = argc == 4 ? argv[3] : "h264";
    if ((argc != 1 && argc != 3 && argc != 4) ||
        !Select(argc == 1 ? "0" : argv[1], devices.cameras, config.capture.video_device) ||
        !Select(argc == 1 ? "0" : argv[2], devices.microphones, config.capture.audio_device) ||
        (codec != "h264" && codec != "h265")) {
        std::cerr << "Usage: video_audio_demo [--test] [camera-index microphone-index [h264|h265]]\n"
                     "Use --list to see DirectShow devices. Both inputs are required.\n";
        return 1;
    }
    config.video.codec = codec == "h265" ? VideoCodec::H265 : VideoCodec::H264;
    config.audio.codec = AudioCodec::PCMA;
    config.mute_playback = test;
#ifdef IRIS_MEDIA_GRAPH_RTP
    std::cout << "Audio and video over RTP/RTCP on UDP loopback (127.0.0.1).\n";
#else
    std::cout << "RTP disabled at build time. Using direct codec connections.\n";
#endif
    if (test) std::cout << "Testing " << codec << " and PCMA for 3 seconds with playback muted.\n";
    else std::cout << "Live microphone playback. Use headphones to avoid feedback.\n"
                      "Close the preview or press Esc to stop.\n";
    std::cout.flush();
    VideoAudioGraph graph;
    int ret = graph.Run(config, std::chrono::seconds(test ? 3 : 0));
    if (test) {
#ifdef IRIS_MEDIA_GRAPH_RTP
        std::cout << "RTP packets received over UDP: video " << graph.video_rtp_packets()
                  << ", audio " << graph.audio_rtp_packets() << '\n';
        if (!ret && (!graph.video_rtp_packets() || !graph.audio_rtp_packets())) ret = -EIO;
#endif
        std::cout << "Video frames rendered: " << graph.frames_rendered()
                  << ", audio samples written: " << graph.samples_written()
                  << ", dropped: " << graph.samples_dropped() << '\n';
        if (!ret && (graph.frames_rendered() < 2 || !graph.samples_written() || graph.samples_dropped()))
            ret = -EIO;
    }
    if (ret) std::cerr << "Media graph error " << ret << '\n';
    return ret ? 1 : 0;
}
