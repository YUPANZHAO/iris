#include "video_audio_graph.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <mmsystem.h>
#undef NDEBUG
#include <cassert>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace iris::media_graph;
using namespace std::chrono_literals;

// Keep the real capture thread, codec nodes, window and playback device.
// Substitute paced test pictures and silence only at the DirectShow boundary.
extern "C" const AVInputFormat* TestFindInputFormat(const char*) {
    return av_find_input_format("lavfi");
}

extern "C" int TestOpenInput(AVFormatContext** ctx, const char* url,
                             const AVInputFormat* fmt, AVDictionary** options) {
    const bool moving = std::string(url) == "video=moving:audio=silence";
    assert(moving || std::string(url) == "video=pattern:audio=silence");
    // Reproduce the apartment used by DirectShow on the producer thread.
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    };
    thread_local Apartment apartment;
    assert(SUCCEEDED(apartment.result));
    av_dict_set(options, "audio_buffer_size", nullptr, 0);
    std::string source = moving ? "testsrc2=" : "color=c=red:";
    source += "size=640x480:rate=25,realtime[out0];"
              "anullsrc=r=8000:cl=mono:n=160,arealtime[out1]";
    return avformat_open_input(ctx, source.c_str(), fmt, options);
}

struct TestGraph : VideoAudioGraph {
    template<class T>
    std::shared_ptr<T> Find() {
        assert(nodes_.size() == 7);
        for (const auto& [id, item] : nodes_)
            if (auto result = std::dynamic_pointer_cast<T>(node(id))) return result;
        return {};
    }
};

template<class Condition>
bool WaitFor(Condition condition) {
    auto deadline = std::chrono::steady_clock::now() + 4s;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

// Ask only our own window to paint into an offscreen bitmap.
bool HasRedPicture(HWND window) {
    RECT rect{};
    GetClientRect(window, &rect);
    HDC dc = GetDC(window);
    HDC copy = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, rect.right, rect.bottom);
    auto original = SelectObject(copy, bitmap);
    SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(copy), PRF_CLIENT);
    COLORREF center = GetPixel(copy, rect.right / 2, rect.bottom / 2);
    COLORREF edge = GetPixel(copy, 2, rect.bottom / 2);
    SelectObject(copy, original);
    DeleteObject(bitmap);
    DeleteDC(copy);
    ReleaseDC(window, dc);
    return GetRValue(center) > 210 && GetGValue(center) < 40 && GetBValue(center) < 40 &&
           edge == RGB(0, 0, 0);
}

int main() {
    if (waveOutGetNumDevs() == 0) return 77;
    TestGraph graph;
    auto audio = graph.Find<WindowsAudioRenderNode>();
    auto video = graph.Find<WindowsVideoRenderNode>();
    assert(audio && video && audio->port("in") && video->port("in"));
    assert(!audio->port("out") && !video->port("out"));
    VideoAudioGraph::Config config;
    config.window = {L"Iris graph test " + std::to_wstring(GetCurrentProcessId()), 480, 270};
    config.capture.video_device = "pattern";
    config.capture.audio_device = "silence";
    for (auto codec : {VideoCodec::H264, VideoCodec::H265}) {
        config.video.codec = codec;
        config.audio.codec = codec == VideoCodec::H264 ? AudioCodec::PCMA : AudioCodec::PCMU;
        assert(graph.Start(config) == 0);
        assert(graph.Start(config) < 0);
        HWND hwnd = FindWindowW(L"IrisMediaGraph.Video", config.window.title.c_str());
        assert(hwnd);
        assert(WaitFor([&] {
            graph.Process();
            return graph.running() && audio->samples_written() >= 1600 && HasRedPicture(hwnd)
                   && video->frames_rendered() > 0;
        }));
        if (codec == VideoCodec::H264) {
            PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
            assert(WaitFor([&] { return !graph.running(); }));
        }
        assert(graph.Stop() == 0 && graph.Stop() == 0);
#ifdef IRIS_MEDIA_GRAPH_RTP
        assert(graph.video_rtp_packets() > 0 && graph.audio_rtp_packets() >= 10);
#endif
        assert(!IsWindow(hwnd) && !video->running() && !audio->running());
    }
#ifdef IRIS_MEDIA_GRAPH_RTP
    // Use the demo's timed run loop across a report interval. Motion produces
    // larger frames that require multiple RTP packets per access unit.
    config.capture.video_device = "moving";
    config.video.codec = VideoCodec::H264;
    config.audio.codec = AudioCodec::PCMA;
    config.mute_playback = true;
    assert(graph.Run(config, 2s) == 0);
    assert(graph.frames_rendered() >= 2 && graph.video_rtp_packets() > graph.frames_rendered());
    assert(graph.samples_written() >= 1600 && graph.audio_rtp_packets() >= 10);
#endif
}
