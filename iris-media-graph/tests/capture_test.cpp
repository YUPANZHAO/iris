#include "nodes/source/ffmpeg_capture_node.h"
#undef NDEBUG
#include <cassert>
#include <chrono>
#include <functional>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace iris::media_graph;
using namespace std::chrono_literals;
using A = AudioSampleFormat;
using V = VideoPixelFormat;

extern "C" const AVInputFormat* TestFindInputFormat(const char* name) {
    assert(std::string(name) == "dshow");
    return av_find_input_format("lavfi");
}

extern "C" int TestOpenInput(AVFormatContext** ctx, const char* url,
                             const AVInputFormat* fmt, AVDictionary** options) {
    const std::string device(url);
    av_dict_set(options, "audio_buffer_size", nullptr, 0);
    if (device == "video=invalid:audio=tone") return AVERROR(EINVAL);
    const bool live = device == "video=live:audio=tone";
    assert(live || device == "video=pattern:audio=tone");
    std::string duration = live ? "" : ":duration=1";
    auto graph = "testsrc=size=32x24:rate=5" + duration +
                 "[out0];sine=sample_rate=8000" + duration + "[out1]";
    return avformat_open_input(ctx, graph.c_str(), fmt, options);
}

struct Sink : MediaPort {
    std::vector<MediaPacketPtr> frames;
    std::function<void()> callback;
    std::thread::id caller = std::this_thread::get_id();

    void OnPacket(MediaPacketPtr packet) override {
        assert(std::this_thread::get_id() != caller);
        frames.push_back(std::move(packet));
        if (callback) callback();
    }
};

int main(int argc, char** argv) {
    static_assert(AudioFrameParams{}.pts_us == kNoPts);
    static_assert(VideoFrameParams{}.pts_us == kNoPts);
    std::string mode = argc > 1 ? argv[1] : "eof";
    FFmpegCaptureNode node;
    auto a = std::make_shared<Sink>();
    auto v = std::make_shared<Sink>();
    node.port("audio")->Link(a);
    node.port("video")->Link(v);
    FFmpegCaptureNode::Config config;
    config.audio_device = "tone";
    config.video_device = "pattern";

    if (mode == "lifecycle") {
        config.video_device = "invalid";
        assert(node.Run(config) < 0 && !node.running());
        config.video_device = "live";
        v->callback = [&] { node.Stop(); };
        for (int i = 1; i <= 3; ++i) {
            assert(node.Run(config) == 0);
            while (node.running()) std::this_thread::sleep_for(1ms);
            assert(v->frames.size() == i && node.last_error() == 0);
        }
        node.Stop();
        node.Stop();
        v->callback = [] { std::this_thread::sleep_for(5ms); };
        {
            FFmpegCaptureNode temporary;
            temporary.port("video")->Link(v);
            assert(temporary.Run(config) == 0);
        }
        return 0;
    }

    auto check = [&] {
        a->frames.clear();
        v->frames.clear();
        assert(node.Run(config) == 0);
        if (mode == "stop") {
            assert(node.Run(config) < 0);
            std::this_thread::sleep_for(3s);
            assert(node.running());
        } else {
            while (node.running()) std::this_thread::sleep_for(1ms);
        }
        node.Stop();
        assert(!node.running() && node.last_error() == 0);
        int samples = 0;
        for (auto& p : a->frames) {
            auto& info = std::get<AudioFrameParams>(p->params);
            assert(p->type == MediaType::AUDIO && info.format == config.audio_format);
            assert(!info.planar && info.pts_us == samples * 125);
            assert(p->payload->size() == (info.format == A::S16 ? 2 : 4) * info.samples_per_channel);
            samples += info.samples_per_channel;
        }
        if (mode == "stop") {
            assert(samples >= 16000 && v->frames.size() >= 10);
        } else {
            assert(samples == 8000 && v->frames.size() == 5);
        }
        int64_t pts = 0;
        for (auto& p : v->frames) {
            auto& info = std::get<VideoFrameParams>(p->params);
            assert(p->type == MediaType::VIDEO && info.format == config.video_format);
            assert(info.pts_us == pts);
            pts += 200000;
            assert(p->payload->size() == (info.format == V::RGB24 ? 2304 : 1152));
        }
    };
    if (mode == "formats") {
        for (auto audio : {A::S16, A::S32}) {
            for (auto video : {V::YUV420P, V::NV12, V::RGB24}) {
                config.audio_format = audio;
                config.video_format = video;
                check();
            }
        }
    } else {
        if (mode == "stop") {
            config.video_device = "live";
            config.audio_format = A::S32;
            config.video_format = V::NV12;
            v->callback = [] { std::this_thread::sleep_for(200ms); };
        }
        check();
    }
}
