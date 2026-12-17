#include "core/media_session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using namespace iris::media_graph;

int main(int argc, char** argv) {
    const bool forceNull =
        std::find(argv, argv + argc, std::string("--null-input")) !=
        argv + argc;
    const bool audioOnly =
        std::find(argv, argv + argc, std::string("--audio-only")) !=
        argv + argc;
    const bool videoOnly =
        std::find(argv, argv + argc, std::string("--video-only")) !=
        argv + argc;

    iris::MediaRuntimeConfig config;
    config.audioEnabled = !videoOnly;
    config.videoEnabled = !audioOnly;
    config.audioInput = forceNull ? "null" : "lavfi:sine=frequency=440:sample_rate=44100";
    config.videoInput = forceNull ? "null" : "lavfi:testsrc=size=320x180:rate=15";
    config.videoWidth = 320;
    config.videoHeight = 180;
    config.videoFps = 15;
    config.codecPreferences = {{AudioCodec::Opus, 109, 48000, 2},
                               {VideoCodec::H264, 102, 90000}};

    const iris::CallId callerId{"media-loopback-caller"};
    const iris::CallId calleeId{"media-loopback-callee"};
    std::atomic<int> callerAudioFrames{0};
    std::atomic<int> calleeAudioFrames{0};
    std::atomic<int> previews{0}, remoteFrames{0};
    iris::core::MediaSession caller(
        callerId,
        "sip:caller@example.com",
        config,
        [&callerAudioFrames] {
            return iris::AudioFrameCallback(
                [&callerAudioFrames](const iris::CallId&, const MediaPacket& packet) {
                    const auto* audio = std::get_if<AudioFrameParams>(&packet.params);
                    if (!audio || audio->format != AudioSampleFormat::S16 || audio->sample_rate != 48000 ||
                        !packet.payload || !packet.payload->size()) return;
                    callerAudioFrames.fetch_add(1);
                });
        },
        [&] {
            return iris::VideoFrameCallback([&](const iris::CallId& id, iris::VideoFrameKind kind,
                                                const MediaPacket& packet) {
                const auto* frame = std::get_if<VideoFrameParams>(&packet.params);
                if (id.value != callerId.value || !frame || frame->format != VideoPixelFormat::YUV420P ||
                    frame->width != 320 || frame->height != 180 || !packet.payload ||
                    packet.payload->size() != 320 * 180 * 3 / 2) return;
                if (kind == iris::VideoFrameKind::LocalPreview) ++previews;
                else ++remoteFrames;
            });
        });
    iris::core::MediaSession callee(
        calleeId,
        "sip:callee@example.com",
        config,
        [&calleeAudioFrames] {
            return iris::AudioFrameCallback(
                [&calleeAudioFrames](const iris::CallId&, const MediaPacket& packet) {
                    const auto* audio = std::get_if<AudioFrameParams>(&packet.params);
                    if (!audio || audio->format != AudioSampleFormat::S16 || audio->sample_rate != 48000 ||
                        !packet.payload || !packet.payload->size()) return;
                    calleeAudioFrames.fetch_add(1);
                });
        },
        [] { return iris::VideoFrameCallback{}; });

    std::string offerSdp;
    const auto offer = caller.prepareOutgoing(&offerSdp);
    if (!offer.ok) {
        std::cerr << "offer failed: " << offer.message << '\n';
        return 1;
    }
    if ((!videoOnly && offerSdp.find("a=rtpmap:109 opus/48000/2") == std::string::npos) ||
        (!audioOnly && offerSdp.find("a=rtpmap:102 H264/90000") == std::string::npos)) {
        std::cerr << "configured graph payload formats missing from SDP\n";
        return 1;
    }
    std::string answerSdp;
    const auto answer =
        callee.prepareAnswer(offerSdp, &answerSdp);
    if (!answer.ok) {
        std::cerr << "answer failed: " << answer.message << '\n';
        return 1;
    }
    const auto applied = caller.applyRemoteAnswer(answerSdp);
    if (!applied.ok) {
        std::cerr << "apply answer failed: " << applied.message << '\n';
        return 1;
    }
    const auto callerStarted = caller.start();
    const auto calleeStarted = callee.start();
    if (!callerStarted.ok || !calleeStarted.ok) {
        std::cerr << "media start failed: "
                  << callerStarted.message << ' '
                  << calleeStarted.message << '\n';
        return 1;
    }

    using namespace std::chrono_literals;
    auto waitFor = [](auto condition) {
        for (int i = 0; i < 150; ++i) {
            if (condition()) return true;
            std::this_thread::sleep_for(20ms);
        }
        return false;
    };
    if (!waitFor([&] {
            return (videoOnly || (callerAudioFrames > 0 && calleeAudioFrames > 0)) &&
                   (audioOnly || (previews > 0 && remoteFrames > 0 &&
                                  callee.stats().videoFramesDecoded > 0));
        })) {
        std::cerr << "missing callback or decoded frames, audio=" << callerAudioFrames
                  << " preview=" << previews << " remote=" << remoteFrames << '\n';
        return 1;
    }

    if (!audioOnly && !videoOnly) {
        auto checkPaused = [&](iris::MediaKind kind) {
            const bool audio = kind == iris::MediaKind::AUDIO;
            if (!caller.setMuted(kind, true).ok) return false;
            std::this_thread::sleep_for(150ms); // Drain packets already in flight.
            const auto before = callee.stats();
            const int local = previews.load();
            const auto inbound = caller.stats();
            std::this_thread::sleep_for(300ms);
            const auto after = callee.stats();
            if (audio) {
                if (after.audioFramesDecoded != before.audioFramesDecoded ||
                    after.videoFramesDecoded <= before.videoFramesDecoded ||
                    caller.stats().audioFramesDecoded <= inbound.audioFramesDecoded) return false;
            } else {
                if (after.videoFramesDecoded != before.videoFramesDecoded || previews != local ||
                    after.audioFramesDecoded <= before.audioFramesDecoded ||
                    caller.stats().videoFramesDecoded <= inbound.videoFramesDecoded) return false;
            }
            if (!caller.setMuted(kind, false).ok) return false;
            return waitFor([&] {
                return audio ? callee.stats().audioFramesDecoded > after.audioFramesDecoded
                             : callee.stats().videoFramesDecoded > after.videoFramesDecoded;
            });
        };
        if (!checkPaused(iris::MediaKind::AUDIO) || !checkPaused(iris::MediaKind::VIDEO)) {
            std::cerr << "independent track pause/resume failed\n";
            return 1;
        }
        if (!caller.suspend().ok || !caller.start().ok) return 1;
        if (!caller.setMuted(iris::MediaKind::AUDIO, true).ok ||
            !caller.createReinviteOffer(MediaDirection::SendRecv, MediaDirection::SendOnly,
                                        &offerSdp).ok ||
            !callee.createReinviteAnswer(offerSdp, &answerSdp).ok ||
            !callee.applyIncomingOffer(offerSdp).ok ||
            !caller.applyRemoteAnswer(answerSdp).ok ||
            !waitFor([&] { return callee.stats().videoFramesDecoded > 2 &&
                                  caller.stats().audioFramesDecoded > 2; }) ||
            callee.stats().audioFramesDecoded || caller.stats().videoFramesDecoded ||
            !caller.setMuted(iris::MediaKind::AUDIO, false).ok ||
            !waitFor([&] { return callee.stats().audioFramesDecoded > 0; })) {
            std::cerr << "re-INVITE direction or mute state failed\n";
            return 1;
        }
    }
    caller.stop();
    callee.stop();
    if (!caller.stats().bytesSent || !callee.stats().bytesReceived ||
        caller.stats().sendErrors || callee.stats().sendErrors) return 1;
    std::cout << "media frames decoded\n";
    return 0;
}
