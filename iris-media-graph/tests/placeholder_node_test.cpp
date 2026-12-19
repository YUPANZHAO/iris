#include "nodes/source/placeholder_node.h"
#include "tools/callback_port.h"
#include "tools/ffmpeg_bgra_converter.h"

#undef NDEBUG
#include <cassert>
#include <chrono>
#include <future>

using namespace iris::media_graph;
using namespace std::chrono_literals;

int main() {
    PlaceholderNode source;
    assert(!source.running());
    assert(source.Run({VideoPixelFormat::YUV420P, 31, 32}, 30) < 0);
    assert(source.Run({AudioSampleFormat::S16, 0, 1, 160, false}) < 0);

    std::promise<void> audioReady;
    int frames = 0;
    auto audio = std::make_shared<CallbackPort>([&](MediaPacketPtr packet) {
        assert(packet->type == MediaType::AUDIO);
        const auto& p = std::get<AudioFrameParams>(packet->params);
        assert(p.channels == 1 && p.sample_rate == 8000 && p.samples_per_channel == 160);
        assert(p.pts_us % 20000 == 0);
        const auto& data = *packet->payload;
        assert(data.size() == 320);
        assert(std::all_of(data.data(), data.data() + data.size(), [](uint8_t v) { return !v; }));
        if (++frames == 2) audioReady.set_value();
    });
    source.port("audio")->Link(audio);
    const AudioFrameParams pcm{AudioSampleFormat::S16, 8000, 1, 160, false};
    assert(source.Run(pcm) == 0 && source.running());
    assert(source.Run(pcm) < 0);
    assert(audioReady.get_future().wait_for(2s) == std::future_status::ready);
    source.Stop();

    std::promise<MediaPacketPtr> videoReady;
    auto video = std::make_shared<CallbackPort>([&](MediaPacketPtr packet) {
        source.Stop();
        videoReady.set_value(std::move(packet));
    });
    source.port("video")->Link(video);
    assert(source.Run({VideoPixelFormat::YUV420P, 128, 72}, 1, "SIP") == 0);
    auto frame = videoReady.get_future().get();
    assert(!source.running() && frame->type == MediaType::VIDEO);
    assert(std::get<VideoFrameParams>(frame->params).pts_us == 0);
    assert(frame->payload->size() == 128 * 72 * 3 / 2);
    FFmpegBgraConverter converter;
    std::vector<uint8_t> pixels;
    assert(converter.Convert(*frame, pixels) == 0 && pixels.size() == 128 * 72 * 4);
    bool hasText = false;
    for (size_t i = 0; i < pixels.size(); i += 4) {
        assert(pixels[i + 3] == 255);
        if (pixels[i] > 200) hasText = true;
    }
    assert(hasText);
    source.Stop();
}
