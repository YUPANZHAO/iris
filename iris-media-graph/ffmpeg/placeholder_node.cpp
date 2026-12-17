#include "placeholder_node.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>

#include <algorithm>
#include <cctype>
#include <string_view>

namespace iris::media_graph {
namespace {

std::string_view glyph(char character) {
    switch (character) {
    case '0': return "111101101101111";
    case '1': return "010110010010111";
    case '2': return "110001010100111";
    case '3': return "110001010001110";
    case '4': return "101101111001001";
    case '5': return "111100110001110";
    case '6': return "011100111101111";
    case '7': return "111001010010010";
    case '8': return "111101111101111";
    case '9': return "111101111001110";
    case 'A': return "010101111101101";
    case 'B': return "110101110101110";
    case 'C': return "011100100100011";
    case 'D': return "110101101101110";
    case 'E': return "111100110100111";
    case 'F': return "111100110100100";
    case 'G': return "011100101101011";
    case 'H': return "101101111101101";
    case 'I': return "111010010010111";
    case 'J': return "001001001101010";
    case 'K': return "101101110101101";
    case 'L': return "100100100100111";
    case 'M': return "101111111101101";
    case 'N': return "110101101101101";
    case 'O': return "010101101101010";
    case 'P': return "110101110100100";
    case 'Q': return "010101101111011";
    case 'R': return "110101110101101";
    case 'S': return "011100010001110";
    case 'T': return "111010010010010";
    case 'U': return "101101101101111";
    case 'V': return "101101101101010";
    case 'W': return "101101111111101";
    case 'X': return "101101010101101";
    case 'Y': return "101101010010010";
    case 'Z': return "111001010100111";
    case '.': return "000000000000010";
    case ',': return "000000000010100";
    case '-': return "000000111000000";
    case '_': return "000000000000111";
    case ':': return "000010000010000";
    case '@': return "010101111100011";
    case '/': return "001001010100100";
    case '+': return "000010111010000";
    case '=': return "000111000111000";
    case '(': return "001010010010001";
    case ')': return "100010010010100";
    case ' ': return "000000000000000";
    default: return "110001010000010";
    }
}

std::vector<char> displayCharacters(const std::string& text) {
    std::vector<char> result;
    for (std::size_t index = 0; index < text.size();) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte < 0x80) {
            const auto character = static_cast<char>(byte);
            result.push_back(
                character >= 'a' && character <= 'z'
                    ? static_cast<char>(
                          std::toupper(
                              static_cast<unsigned char>(character)))
                    : character);
            ++index;
            continue;
        }
        result.push_back('?');
        do {
            ++index;
        } while (index < text.size() &&
                 (static_cast<unsigned char>(text[index]) & 0xc0) ==
                     0x80);
    }
    return result;
}

void renderText(std::vector<std::uint8_t>& pixels,
                const VideoFrameParams& format,
                const std::string& text) {
    const auto characters = displayCharacters(text);
    if (characters.empty()) {
        return;
    }
    constexpr int glyphWidth = 3;
    constexpr int glyphHeight = 5;
    constexpr int glyphSpacing = 1;
    const auto textWidth =
        static_cast<int>(characters.size()) *
            (glyphWidth + glyphSpacing) -
        glyphSpacing;
    const auto scale = std::max(
        1,
        std::min(
            (format.width * 4 / 5) / std::max(1, textWidth),
            (format.height / 2) / glyphHeight));
    const auto width = textWidth * scale;
    const auto height = glyphHeight * scale;
    const auto originX = (format.width - width) / 2;
    const auto originY = (format.height - height) / 2;
    constexpr uint8_t textValue = 235;

    for (std::size_t glyphIndex = 0;
         glyphIndex < characters.size();
         ++glyphIndex) {
        const auto rows = glyph(characters[glyphIndex]);
        for (int row = 0; row < glyphHeight; ++row) {
            for (int column = 0; column < glyphWidth; ++column) {
                if (rows[static_cast<std::size_t>(
                        row * glyphWidth + column)] != '1') {
                    continue;
                }
                for (int scaleY = 0; scaleY < scale; ++scaleY) {
                    for (int scaleX = 0; scaleX < scale; ++scaleX) {
                        const auto x =
                            originX +
                            static_cast<int>(glyphIndex) *
                                (glyphWidth + glyphSpacing) *
                                scale +
                            column * scale + scaleX;
                        const auto y =
                            originY + row * scale + scaleY;
                        if (x >= 0 && x < format.width &&
                            y >= 0 && y < format.height) {
                            pixels[static_cast<size_t>(y) * format.width + x] = textValue;
                        }
                    }
                }
            }
        }
    }
}

} // namespace

struct PlaceholderNode::Worker {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stopped{false};

    void Produce(MediaPortPtr output, MediaPacket frame, int64_t duration, int64_t rate) {
        using namespace std::chrono;
        const auto start = steady_clock::now();
        int64_t index = 0;
        while (!stopped) {
            const auto pts = index * duration * 1'000'000 / rate;
            if (auto* audio = std::get_if<AudioFrameParams>(&frame.params)) audio->pts_us = pts;
            else std::get<VideoFrameParams>(frame.params).pts_us = pts;
            try {
                output->PushPacket(std::make_shared<MediaPacket>(frame));
            } catch (...) {
                stopped = true;
                break;
            }
            // Skip missed deadlines instead of producing a burst after a slow sink.
            const auto elapsed = duration_cast<microseconds>(steady_clock::now() - start).count();
            index = std::max<int64_t>(index + 1, elapsed * rate / (duration * 1'000'000) + 1);
            auto deadline = start + microseconds(index * duration * 1'000'000 / rate);
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_until(lock, deadline, [this] { return stopped.load(); });
        }
    }
};

PlaceholderNode::PlaceholderNode() : MediaNode("PlaceholderNode") {
    AddPort(std::make_shared<MediaPort>("audio"));
    AddPort(std::make_shared<MediaPort>("video"));
}

PlaceholderNode::~PlaceholderNode() { Stop(); }

int PlaceholderNode::Run(AudioFrameParams audio) {
    if (audio.sample_rate <= 0 || audio.channels < 1 || audio.channels > 8 ||
        audio.samples_per_channel <= 0 || audio.samples_per_channel > audio.sample_rate ||
        (audio.format != AudioSampleFormat::S16 && audio.format != AudioSampleFormat::S32))
        return -EINVAL;
    const size_t size = static_cast<size_t>(audio.samples_per_channel) * audio.channels *
                        (audio.format == AudioSampleFormat::S16 ? 2 : 4);
    try {
        return Start({MediaType::AUDIO, audio, std::make_shared<MediaBuffer>(std::vector<uint8_t>(size))},
                     audio.samples_per_channel, audio.sample_rate);
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}

int PlaceholderNode::Run(VideoFrameParams video, int fps, const std::string& label) {
    if (video.format != VideoPixelFormat::YUV420P || video.width <= 0 || video.height <= 0 ||
        video.width % 2 || video.height % 2 || video.width > 16384 || video.height > 16384 ||
        fps <= 0 || fps > 1000) return -EINVAL;
    try {
        const auto size = static_cast<size_t>(video.width) * video.height;
        std::vector<uint8_t> pixels(size * 3 / 2, 128);
        std::fill_n(pixels.begin(), size, 16);
        renderText(pixels, video, label);
        return Start({MediaType::VIDEO, video, std::make_shared<MediaBuffer>(std::move(pixels))},
                     1, fps);
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}

int PlaceholderNode::Start(MediaPacket frame, int64_t duration, int64_t rate) {
    auto output = port(to_string(frame.type));
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_) return -EBUSY;
    auto worker = std::make_shared<Worker>();
    try {
        worker->thread = std::thread(&Worker::Produce, worker, output, std::move(frame), duration, rate);
    } catch (const std::system_error&) { return -EAGAIN; }
    worker_ = std::move(worker);
    return 0;
}

void PlaceholderNode::Stop() {
    std::shared_ptr<Worker> worker;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker = std::move(worker_);
    }
    if (!worker) return;
    {
        std::lock_guard<std::mutex> lock(worker->mutex);
        worker->stopped = true;
    }
    worker->wake.notify_one();
    // A sink may stop or destroy the node from its own callback.
    if (worker->thread.get_id() == std::this_thread::get_id()) worker->thread.detach();
    else worker->thread.join();
}

bool PlaceholderNode::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return worker_ && !worker_->stopped;
}

} // namespace iris::media_graph
