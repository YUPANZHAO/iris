#include "windows_audio_render_node.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <cerrno>
#include <cstring>
#include <deque>

namespace iris::media_graph {

struct WindowsAudioRenderNode::InputPort final : MediaPort {
    InputPort() : MediaPort("in") {}

    struct Block {
        WAVEHDR header{};
        std::vector<int16_t> pcm;
    };

    std::mutex mutex;
    HWAVEOUT device = nullptr;
    WAVEFORMATEX format{};
    // waveOut owns the header and sample addresses until unprepare succeeds.
    std::deque<Block> queue;
    size_t queued_bytes = 0;
    uint64_t written = 0;
    uint64_t dropped = 0;
    bool muted = false;
    bool active = false;
    int error = 0;

    void Close() {
        if (!device) return;
        waveOutReset(device);
        for (auto& block : queue)
            waveOutUnprepareHeader(device, &block.header, sizeof(WAVEHDR));
        waveOutClose(device);
        device = nullptr;
        queue.clear();
        queued_bytes = 0;
    }

    int Open(const AudioFrameParams& p) {
        if (device && format.nSamplesPerSec == p.sample_rate && format.nChannels == p.channels)
            return 0;
        Close();
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = static_cast<WORD>(p.channels);
        format.nSamplesPerSec = p.sample_rate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = format.nChannels * sizeof(int16_t);
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
        MMRESULT result = waveOutOpen(&device, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
        return result == MMSYSERR_NOERROR ? 0 : -static_cast<int>(result);
    }

    int Write(const AudioFrameParams& p, const MediaBuffer& payload) {
        if (p.channels < 1 || p.channels > 2 || p.sample_rate <= 0 ||
            p.sample_rate > 384000 || p.samples_per_channel <= 0 ||
            (p.format != AudioSampleFormat::S16 && p.format != AudioSampleFormat::S32))
            return -EINVAL;
        const size_t samples = size_t(p.samples_per_channel) * p.channels;
        const size_t bytes = p.format == AudioSampleFormat::S16 ? 2 : 4;
        if (samples > MAXDWORD / bytes || payload.size() != samples * bytes) return -EINVAL;
        int ret = Open(p);
        if (ret < 0) return ret;

        while (!queue.empty()) {
            auto& header = queue.front().header;
            MMRESULT result = waveOutUnprepareHeader(device, &header, sizeof(header));
            if (result == WAVERR_STILLPLAYING) break;
            if (result != MMSYSERR_NOERROR) return -static_cast<int>(result);
            queued_bytes -= header.dwBufferLength;
            queue.pop_front();
        }
        // Keep the capture thread nonblocking if the device falls behind.
        if (queued_bytes >= format.nAvgBytesPerSec / 4) {
            dropped += p.samples_per_channel;
            return 0;
        }
        std::vector<int16_t> pcm(samples);
        if (!p.planar && bytes == 2) {
            std::memcpy(pcm.data(), payload.data(), payload.size());
        } else {
            for (size_t i = 0; i < samples; ++i) {
                size_t index = p.planar ? (i % p.channels) * p.samples_per_channel + i / p.channels : i;
                // Windows PCM is little-endian. Use the high 16 bits of S32.
                std::memcpy(&pcm[i], payload.data() + index * bytes + bytes - 2, 2);
            }
        }
        // Silence only our output. Never change the Windows device volume.
        if (muted) std::fill(pcm.begin(), pcm.end(), 0);
        auto& block = queue.emplace_back();
        block.pcm = std::move(pcm);
        auto& header = block.header;
        header.lpData = reinterpret_cast<LPSTR>(block.pcm.data());
        header.dwBufferLength = static_cast<DWORD>(samples * sizeof(int16_t));
        MMRESULT result = waveOutPrepareHeader(device, &header, sizeof(header));
        if (result == MMSYSERR_NOERROR) {
            result = waveOutWrite(device, &header, sizeof(header));
            if (result != MMSYSERR_NOERROR)
                waveOutUnprepareHeader(device, &header, sizeof(header));
        }
        if (result != MMSYSERR_NOERROR) {
            queue.pop_back();
            return -static_cast<int>(result);
        }
        queued_bytes += header.dwBufferLength;
        written += p.samples_per_channel;
        return 0;
    }

    void OnPacket(MediaPacketPtr packet) override {
        if (!packet || packet->type != MediaType::AUDIO) return;
        const auto* params = std::get_if<AudioFrameParams>(&packet->params);
        if (!params) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (!active || error) return;
        error = packet->payload ? Write(*params, *packet->payload) : -EINVAL;
    }
};

WindowsAudioRenderNode::WindowsAudioRenderNode()
    : MediaNode("WindowsAudioRenderNode"), input_(std::make_shared<InputPort>()) {
    AddPort(input_);
}

WindowsAudioRenderNode::~WindowsAudioRenderNode() { Clear(); }

int WindowsAudioRenderNode::Init(bool muted) {
    std::lock_guard<std::mutex> lock(input_->mutex);
    if (input_->active) return -EBUSY;
    input_->active = true;
    input_->error = 0;
    input_->written = 0;
    input_->dropped = 0;
    input_->muted = muted;
    return 0;
}

void WindowsAudioRenderNode::Clear() {
    std::lock_guard<std::mutex> lock(input_->mutex);
    input_->active = false;
    input_->Close();
}

bool WindowsAudioRenderNode::running() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->active && !input_->error;
}

int WindowsAudioRenderNode::last_error() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->error;
}

uint64_t WindowsAudioRenderNode::samples_written() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->written;
}

uint64_t WindowsAudioRenderNode::samples_dropped() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->dropped;
}

} // namespace iris::media_graph
