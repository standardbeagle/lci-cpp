#pragma once

// What the bindings that run a real IndexServer share while they bring it to a moment of their model.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>

namespace lci::model_driver {

/// For what has to happen. Past it the driver is at fault, and says what did not come.
inline constexpr std::chrono::seconds kLimit{30};

inline void write_file(const std::filesystem::path& path,
                       const std::string& text) {
    std::ofstream out(path);
    out << text;
    out.close();
    if (!out) throw std::runtime_error("cannot write " + path.string());
}

inline void wait_until(const std::function<bool()>& condition,
                       const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + kLimit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error(std::string("timed out waiting for ") +
                                     what);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

}  // namespace lci::model_driver
