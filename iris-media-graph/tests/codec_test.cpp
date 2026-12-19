#include "nodes/codec/ffmpeg_audio_decode_node.h"
#include "nodes/codec/ffmpeg_audio_encode_node.h"
#include "nodes/codec/ffmpeg_video_decode_node.h"
#include "nodes/codec/ffmpeg_video_encode_node.h"

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstring>

using namespace iris::media_graph;

struct Sink : MediaPort {
    std::vector<MediaPacketPtr> packets;
    void OnPacket(MediaPacketPtr packet) override { packets.push_back(std::move(packet)); }
};

constexpr int width = 640, height = 480;
constexpr int64_t start = 500'000;

std::shared_ptr<Sink> VideoStream(VideoCodec codec) {
    FFmpegVideoEncodeNode encoder;
    auto sink = std::make_shared<Sink>();
    encoder.port("out")->Link(sink);
    assert(encoder.Init({codec, 2'000'000, 25}) == 0);
    for (int i = 0; i < 6; ++i) {
        std::vector<uint8_t> yuv(width * height * 3 / 2, 128);
        std::fill_n(yuv.begin(), width * height, 45 + i * 15);
        auto packet = std::make_shared<MediaPacket>();
        packet->type = MediaType::VIDEO;
        packet->params = VideoFrameParams{VideoPixelFormat::YUV420P, width, height, start + 40'000 * i};
        packet->payload = std::make_shared<MediaBuffer>(std::move(yuv));
        encoder.port("in")->PushPacket(packet);
        assert(encoder.last_error() == 0);
    }
    assert(encoder.Clear() == 0 && sink->packets.size() == 6);
    return sink;
}

void VideoFilter() {
    const auto h264 = VideoStream(VideoCodec::H264);
    const auto h265 = VideoStream(VideoCodec::H265);
    FFmpegVideoDecodeNode decoder;
    auto sink = std::make_shared<Sink>();
    decoder.port("out")->Link(sink);
    auto in = decoder.port("in");
    assert(decoder.Init({VideoCodec::UNKNOW}) < 0);
    for (auto codec : {VideoCodec::H264, VideoCodec::H265}) {
        auto good = codec == VideoCodec::H264 ? h264 : h265;
        auto other = codec == VideoCodec::H264 ? h265 : h264;
        for (auto fmt : {VideoPixelFormat::YUV420P, VideoPixelFormat::NV12, VideoPixelFormat::RGB24}) {
            sink->packets.clear();
            assert(decoder.Init({codec, fmt}) == 0);
            assert(decoder.Init({codec, fmt}) < 0);
            for (size_t i = 0; i < good->packets.size(); ++i) {
                auto before = sink->packets.size();
                in->PushPacket(other->packets[i]);
                assert(decoder.last_error() == 0 && sink->packets.size() == before);
                in->PushPacket(good->packets[i]);
                assert(decoder.last_error() == 0);
            }
            assert(decoder.Clear() == 0 && !decoder.running());
            in->PushPacket(good->packets.front());
            assert(sink->packets.size() == good->packets.size());
            int i = 0;
            for (const auto& packet : sink->packets) {
                auto& p = std::get<VideoFrameParams>(packet->params);
                assert(packet->type == MediaType::VIDEO && p.format == fmt);
                assert(p.width == width && p.height == height && p.pts_us == start + 40'000 * i);
                const bool rgb = fmt == VideoPixelFormat::RGB24;
                assert(packet->payload->size() == width * height * (rgb ? 6 : 3) / 2);
                int expected = 45 + i++ * 15;
                if (rgb) expected = (expected - 16) * 255 / 219;
                assert(std::abs(packet->payload->data()[0] - expected) <= 6);
            }
        }
    }
}

template<typename T>
MediaPacketPtr AudioFrame(const AudioFrameParams& p, T value) {
    auto packet = std::make_shared<MediaPacket>();
    packet->type = MediaType::AUDIO;
    packet->params = p;
    std::vector<T> samples(p.samples_per_channel * p.channels, value);
    packet->payload = std::make_shared<MediaBuffer>(
        reinterpret_cast<const uint8_t*>(samples.data()), samples.size() * sizeof(T));
    return packet;
}

void AudioFilter() {
    FFmpegAudioEncodeNode encoder;
    auto encoded = std::make_shared<Sink>();
    encoder.port("out")->Link(encoded);
    assert(encoder.Init({AudioCodec::UNKNOW}) < 0);
    for (auto codec : {AudioCodec::PCMA, AudioCodec::PCMU}) {
        assert(encoder.Init({codec}) == 0);
        encoder.port("in")->PushPacket(AudioFrame<int16_t>(
            {AudioSampleFormat::S16, 8000, 1, 160, false, start}, 10000));
        assert(encoder.last_error() == 0 && encoder.Clear() == 0);
        const auto& packet = encoded->packets.back();
        const auto& p = std::get<AudioEncodedParams>(packet->params);
        assert(packet->type == MediaType::AUDIO && p.codec == codec && p.pts_us == start);
        assert(packet->payload->size() == 160);
        assert(packet->payload->data()[0] == (codec == AudioCodec::PCMA ? 0xb6 : 0x9c));
    }
    assert(encoded->packets.size() == 2);
    FFmpegAudioDecodeNode decoder;
    auto decoded = std::make_shared<Sink>();
    decoder.port("out")->Link(decoded);
    auto in = decoder.port("in");
    assert(decoder.Init({AudioCodec::UNKNOW}) < 0);
    for (int i = 0; i < 2; ++i) {
        decoded->packets.clear();
        assert(decoder.Init({i == 0 ? AudioCodec::PCMA : AudioCodec::PCMU}) == 0);
        auto good = encoded->packets[i], other = encoded->packets[1 - i];
        in->PushPacket(other);
        assert(decoded->packets.empty() && decoder.last_error() == 0);
        in->PushPacket(good);
        in->PushPacket(other);
        in->PushPacket(good);
        assert(decoder.Clear() == 0 && decoded->packets.size() == 2);
        for (auto& packet : decoded->packets) {
            const auto& p = std::get<AudioFrameParams>(packet->params);
            assert(p.pts_us == start && p.sample_rate == 8000 && p.channels == 1);
            assert(p.format == AudioSampleFormat::S16 && !p.planar && p.samples_per_channel == 160);
            assert(packet->payload->size() == 320);
            int16_t sample;
            std::memcpy(&sample, packet->payload->data(), sizeof(sample));
            assert(std::abs(sample - 10000) < 400);
        }
    }
}

void Resample() {
    FFmpegAudioEncodeNode encoder;
    FFmpegAudioDecodeNode decoder;
    auto sink = std::make_shared<Sink>();
    encoder.port("out")->Link(decoder.port("in"));
    decoder.port("out")->Link(sink);
    assert(decoder.Init({AudioCodec::PCMA, AudioSampleFormat::S32}) == 0);
    assert(encoder.Init({AudioCodec::PCMA, 8000, 1}) == 0);
    for (int i = 0; i < 5; ++i) {
        encoder.port("in")->PushPacket(AudioFrame<int32_t>(
            {AudioSampleFormat::S32, 48000, 2, 480, true, start + 10000 * i}, 10000 << 16));
        assert(encoder.last_error() == 0 && decoder.last_error() == 0);
    }
    assert(encoder.Clear() == 0 && decoder.Clear() == 0);
    int samples = 0;
    for (const auto& packet : sink->packets) {
        const auto& p = std::get<AudioFrameParams>(packet->params);
        assert(p.format == AudioSampleFormat::S32 && !p.planar);
        assert(p.sample_rate == 8000 && p.channels == 1 && p.pts_us == start + samples * 125);
        assert(packet->payload->size() == p.samples_per_channel * sizeof(int32_t));
        int32_t sample;
        std::memcpy(&sample, packet->payload->data(), sizeof(sample));
        assert(std::abs(sample / 65536 - 10000) < 400);
        samples += p.samples_per_channel;
    }
    assert(samples == 400);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    if (mode == "video") VideoFilter();
    else if (mode == "audio") AudioFilter();
    else if (mode == "resample") Resample();
    else return 1;
}
