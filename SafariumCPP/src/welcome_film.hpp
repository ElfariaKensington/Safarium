#pragma once
#include "image.hpp"
#include <array>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace safarium {

using DecodeJPEG = lg::Image (*)(std::span<const uint8_t>);
lg::Image loadBundledJPEG(const std::filesystem::path& file, DecodeJPEG decode);

// The shipped film is a silent, fixed-rate sequence of independent JPEGs.
// Decode a few frames ahead so a slow JPEG does not stall the window.
class WelcomeFilm {
public:
    static constexpr int frames = 242;
    static constexpr float fps = 60.f;
    WelcomeFilm(const std::filesystem::path& directory, DecodeJPEG decode);
    ~WelcomeFilm();
    lg::Image frame(float seconds);
    lg::Image pearl;

private:
    DecodeJPEG decode_;
    std::vector<uint8_t> bytes_;
    std::array<size_t, frames + 1> offsets_{};
    lg::Image decodeFrame(int index) const;
    lg::Image current_;
    std::array<lg::Image, frames> ready_;
    std::mutex mutex_;
    std::condition_variable changed_;
    int wanted_ = 0, shown_ = 0, next_ = 1;
    bool stop_ = false;
    std::array<std::thread, 2> workers_;
};

} // namespace safarium
