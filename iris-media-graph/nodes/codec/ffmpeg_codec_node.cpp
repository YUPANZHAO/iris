#include "ffmpeg_codec_node.h"
#include "tools/ffmpeg_codec.h"

#include <mutex>

namespace iris::media_graph {

// Retained ports remain inert after Clear. No callback captures the owning node.
struct FFmpegCodecNode::InputPort final : MediaPort {
    InputPort() : MediaPort("in"), output(std::make_shared<MediaPort>("out")) {}

    std::mutex mutex;
    std::unique_ptr<FFmpegCodec> codec;
    MediaPortPtr output;
    int error = 0;

    void OnPacket(MediaPacketPtr packet) override {
        FFmpegCodec::Packets packets;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!codec || !codec->Accept(packet)) return;
            try {
                error = codec->Process(packet, packets);
            } catch (const std::bad_alloc&) {
                error = AVERROR(ENOMEM);
            }
        }
        Publish(packets);
    }

    // Callbacks can query or clear the node, so publish outside the mutex.
    int Publish(FFmpegCodec::Packets& packets) {
        try {
            for (auto& out : packets) output->PushPacket(std::move(out));
            return 0;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            return error = AVERROR_EXTERNAL;
        }
    }
};

FFmpegCodecNode::FFmpegCodecNode(const char* name)
    : MediaNode(name), input_(std::make_shared<InputPort>()) {
    AddPort(input_);
    AddPort(input_->output);
}

FFmpegCodecNode::~FFmpegCodecNode() {
    Clear();
}

int FFmpegCodecNode::InitCodec(std::unique_ptr<FFmpegCodec> codec) {
    std::lock_guard<std::mutex> lock(input_->mutex);
    if (input_->codec) return AVERROR(EBUSY);
    if (!codec->frame || !codec->packet) return input_->error = AVERROR(ENOMEM);
    input_->error = codec->Init();
    if (input_->error == 0) input_->codec = std::move(codec);
    return input_->error;
}

int FFmpegCodecNode::Clear() {
    FFmpegCodec::Packets packets;
    auto input = input_;
    int ret = 0;
    {
        std::lock_guard<std::mutex> lock(input->mutex);
        if (!input->codec) return 0;
        try {
            ret = input->codec->Drain(packets);
        } catch (const std::bad_alloc&) {
            ret = AVERROR(ENOMEM);
        }
        if (ret < 0) input->error = ret;
        input->codec.reset();
    }
    int published = input->Publish(packets);
    return ret < 0 ? ret : published;
}

bool FFmpegCodecNode::running() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->codec != nullptr;
}

int FFmpegCodecNode::last_error() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->error;
}

} // namespace iris::media_graph
