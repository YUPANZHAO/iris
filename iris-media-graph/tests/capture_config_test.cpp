#include "nodes/source/ffmpeg_capture_node.h"
#undef NDEBUG
#include <cassert>
#include <map>

extern "C" {
#include <libavdevice/avdevice.h>
#include <libavutil/opt.h>
}

using namespace iris::media_graph;

static std::string device;
static std::map<std::string, std::string> settings;

extern "C" const AVInputFormat* TestFindInputFormat(const char* name) {
    assert(std::string(name) == "dshow");
    auto fmt = av_find_input_format(name);
    return fmt ? fmt : av_find_input_format("lavfi");
}

// Inspect device requests without opening a physical camera or microphone.
extern "C" int TestOpenInput(AVFormatContext**, const char* url,
                             const AVInputFormat* fmt, AVDictionary** options) {
    device = url;
    settings.clear();
    const AVDictionaryEntry* entry = nullptr;
    while ((entry = av_dict_get(*options, "", entry, AV_DICT_IGNORE_SUFFIX))) {
        settings.emplace(entry->key, entry->value);
        if (fmt == av_find_input_format("dshow")) {
            auto cls = fmt->priv_class;
            assert(av_opt_find(&cls, entry->key, nullptr, 0, AV_OPT_SEARCH_FAKE_OBJ));
        }
    }
    return AVERROR_EXIT;
}

int main() {
    FFmpegCaptureNode node;
    FFmpegCaptureNode::Config config;
    assert(node.Run(config) == AVERROR(EINVAL));
    config.video_device = "Camera";
    config.audio_device = "Microphone";
    config.width = 1280;
    config.height = 720;
    config.fps = 30;
    config.sample_rate = 48000;
    config.channels = 2;
    config.bits_per_sample = 16;
    assert(node.Run(config) == AVERROR_EXIT);
    assert(device == "video=Camera:audio=Microphone");
    assert(settings.size() == 6);
    assert(settings.at("audio_buffer_size") == "20");
    assert(settings.at("video_size") == "1280x720");
    assert(settings.at("framerate") == "30");
    assert(settings.at("sample_rate") == "48000");
    assert(settings.at("channels") == "2");
    assert(settings.at("sample_size") == "16");

    config = {};
    config.video_device = "Camera";
    assert(node.Run(config) == AVERROR_EXIT);
    assert(device == "video=Camera" && settings.empty());
    config.width = 1280;
    assert(node.Run(config) == AVERROR(EINVAL));

    config = {};
    config.audio_device = "Mic";
    assert(node.Run(config) == AVERROR_EXIT);
    assert(device == "audio=Mic" && settings.size() == 1 && settings.at("audio_buffer_size") == "20");
    config.channels = -1;
    assert(node.Run(config) == AVERROR(EINVAL));
}
