#include "rtp_depacketize_node.h"

#include <optional>

namespace iris::media_graph {
namespace {

// Convert single NAL, aggregate (STAP-A/AP) and fragmented (FU-A/FU)
// payloads into Annex B. No interleaving or decoding-order numbers.
struct AccessUnit {
    std::vector<uint8_t> bytes;
    bool damaged = false;
    bool key = false;
    int fragment_type = -1;

    void StartNal(bool hevc, int type) {
        key |= hevc ? (type >= 16 && type <= 23) : type == 5;
        bytes.insert(bytes.end(), {0, 0, 0, 1});
    }

    bool Append(bool hevc, const MediaBuffer& payload) {
        const uint8_t* data = payload.data();
        const size_t size = payload.size();
        const size_t header = hevc ? 2 : 1;
        if (size < header || bytes.size() + size > 16 * 1024 * 1024) return false;
        auto typeOf = [hevc](uint8_t b) { return hevc ? (b >> 1) & 63 : b & 31; };
        const int aggregate = hevc ? 48 : 24;
        const int type = typeOf(data[0]);
        if (type == (hevc ? 49 : 28)) {
            if (size <= header + 1) return false;
            const uint8_t fu = data[header];
            const int original = fu & (hevc ? 63 : 31);
            if ((fu & 0xc0) == 0xc0 || original >= aggregate) return false;
            if (fu & 0x80) {
                if (fragment_type != -1) return false;
                fragment_type = original;
                StartNal(hevc, original);
                if (hevc) {
                    bytes.push_back((data[0] & 0x81) | (original << 1));
                    bytes.push_back(data[1]);
                } else {
                    bytes.push_back((data[0] & 0xe0) | original);
                }
            } else if (fragment_type != original) return false;
            bytes.insert(bytes.end(), data + header + 1, data + size);
            if (fu & 0x40) fragment_type = -1;
            return true;
        }

        if (fragment_type != -1 || type > aggregate) return false;
        if (type != aggregate) {
            StartNal(hevc, type);
            bytes.insert(bytes.end(), data, data + size);
            return true;
        }
        if (size == header) return false;
        for (size_t pos = header; pos < size;) {
            if (size - pos < 2) return false;
            const size_t length = (data[pos] << 8) | data[pos + 1];
            pos += 2;
            if (length < header || length > size - pos || typeOf(data[pos]) >= aggregate)
                return false;
            StartNal(hevc, typeOf(data[pos]));
            bytes.insert(bytes.end(), data + pos, data + pos + length);
            pos += length;
        }
        return true;
    }
};

} // namespace

struct RtpDepacketizeNode::Input final : MediaPort {
    Input(VideoCodec video, AudioCodec audio, int rate, int channels)
        : MediaPort("in"), video(video), audio(audio), rate(rate), channels(channels) {}

    const VideoCodec video;
    const AudioCodec audio;
    const int rate, channels;
    std::weak_ptr<MediaPort> output;
    std::mutex mutex;
    std::optional<RtpPayloadParams> previous;
    int64_t ticks = 0;
    AccessUnit frame;

    void OnPacket(MediaPacketPtr packet) override {
        auto sink = output.lock();
        if (!sink || !packet || packet->type != MediaType::RTP_PAYLOAD || !packet->payload ||
            !packet->payload->size() || rate <= 0) return;
        auto p = std::get_if<RtpPayloadParams>(&packet->params);
        if (!p) return;
        std::unique_lock<std::mutex> lock(mutex);
        if (previous) {
            ticks += static_cast<int32_t>(p->timestamp - previous->timestamp);
            if (p->timestamp != previous->timestamp) frame = {};
            if (p->sequence != static_cast<uint16_t>(previous->sequence + 1))
                frame.damaged = true;
        }
        previous = *p;
        const auto pts = ticks / rate * 1000000 + ticks % rate * 1000000 / rate;
        MediaPacket out;
        if (video == VideoCodec::H264 || video == VideoCodec::H265) {
            if (!frame.damaged && !frame.Append(video == VideoCodec::H265, *packet->payload))
                frame.damaged = true;
            if (!p->marker) return;
            if (!frame.damaged && frame.fragment_type == -1) {
                out.type = MediaType::VIDEO;
                out.params = VideoEncodedParams{video, pts, kNoPts, frame.key};
                out.payload = std::make_shared<MediaBuffer>(std::move(frame.bytes));
            }
            frame = {};
            if (!out.payload) return;
        } else {
            if ((audio != AudioCodec::PCMA && audio != AudioCodec::PCMU && audio != AudioCodec::Opus) ||
                channels <= 0 || (audio != AudioCodec::Opus && packet->payload->size() % channels)) return;
            out.type = MediaType::AUDIO;
            out.params = AudioEncodedParams{audio, rate, channels, pts};
            out.payload = packet->payload;
        }
        lock.unlock();
        sink->PushPacket(std::make_shared<MediaPacket>(std::move(out)));
    }
};

RtpDepacketizeNode::RtpDepacketizeNode(std::shared_ptr<Input> input)
    : MediaNode("RtpDepacketizeNode") {
    auto output = std::make_shared<MediaPort>("out");
    input->output = output;
    AddPort(input);
    AddPort(output);
}

RtpDepacketizeNode::RtpDepacketizeNode(VideoCodec codec)
    : RtpDepacketizeNode(std::make_shared<Input>(codec, AudioCodec::UNKNOW, 90000, 1)) {}

RtpDepacketizeNode::RtpDepacketizeNode(AudioCodec codec, int clock_rate, int channels)
    : RtpDepacketizeNode(std::make_shared<Input>(VideoCodec::UNKNOW, codec, clock_rate, channels)) {}

} // namespace iris::media_graph
