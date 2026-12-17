#include "iris/iris.h"

#include <iostream>

using namespace iris::media_graph;

int main() {
    const auto audioDevices =
        queryMediaDevices(iris::MediaKind::AUDIO);
    const auto videoDevices =
        queryMediaDevices(iris::MediaKind::VIDEO);
    std::cout << "audio devices: " << audioDevices.devices.size()
              << ", video devices: " << videoDevices.devices.size()
              << '\n';

    iris::RuntimeConfig config;
    config.media.audioInput = "null";
    config.media.videoInput = "null";
    iris::Runtime runtime(config);
    runtime.setMediaInput(iris::MediaKind::AUDIO, "null");
    runtime.setMediaInput(iris::MediaKind::VIDEO, "null");

    if (runtime.mediaInput(iris::MediaKind::AUDIO) != "null" ||
        runtime.mediaInput(iris::MediaKind::VIDEO) != "null") {
        std::cerr << "runtime media input selection was not retained\n";
        return 1;
    }
    std::cout << "media source selection API passed\n";
    return 0;
}
