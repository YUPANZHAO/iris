#pragma once

#include <random>
#include <string>

namespace iris::media_graph {

inline std::string generate_uuid() {
    thread_local std::mt19937 rng(std::random_device{}());
    std::string id = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    for (char& c : id) {
        if (c == 'x' || c == 'y')
            c = "0123456789abcdef"[c == 'x' ? rng() & 15 : (rng() & 3) | 8];
    }
    return id;
}

} // namespace iris::media_graph
