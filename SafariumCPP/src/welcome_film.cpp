#include "welcome_film.hpp"
#include <algorithm>
#include <fstream>

namespace safarium {
namespace {
std::vector<uint8_t> readAsset(const std::filesystem::path& file, std::streamoff limit) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size <= 0 || size > limit) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!in.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size)) return {};
    return bytes;
}
} // namespace

lg::Image loadBundledJPEG(const std::filesystem::path& file, DecodeJPEG decode) {
    auto bytes = readAsset(file, 8 * 1024 * 1024);
    return bytes.empty() ? lg::Image{} : decode(bytes);
}

WelcomeFilm::WelcomeFilm(const std::filesystem::path& dir, DecodeJPEG decode)
    : decode_(decode), bytes_(readAsset(dir / "intro.mjpg", 24 * 1024 * 1024)) {
    // Metadata-free Motion JPEG. Index once so a slow frame can skip ahead
    // directly to the presentation time without decoding a backlog.
    constexpr std::array<uint8_t, 2> endMarker{0xff, 0xd9};
    auto cursor = bytes_.begin();
    for (int i = 0; i < frames; ++i) {
        if (bytes_.end() - cursor < 4 || cursor[0] != 0xff || cursor[1] != 0xd8) return;
        cursor = std::search(cursor + 2, bytes_.end(), endMarker.begin(), endMarker.end());
        if (cursor == bytes_.end()) return;
        cursor += 2;
        offsets_[i + 1] = size_t(cursor - bytes_.begin());
    }
    if (cursor != bytes_.end()) return;
    pearl = loadBundledJPEG(dir / "pearl.jpg", decode_);
    if (!pearl) return;
    current_ = decodeFrame(0);
    if (!current_) return;
    auto prefetch = [this] {
        std::unique_lock lock(mutex_);
        while (true) {
            changed_.wait(lock, [this] { return stop_ || next_ <= wanted_ + 5; });
            if (stop_ || next_ >= frames) return;
            const int index = next_++;
            lock.unlock();
            auto image = decodeFrame(index);
            lock.lock();
            if (index > shown_) ready_[index] = std::move(image);
        }
    };
    for (auto& worker : workers_) {
        try { worker = std::thread(prefetch); }
        catch (const std::system_error&) {
            if (!workers_.front().joinable()) current_ = {};
            break;
        }
    }
}

WelcomeFilm::~WelcomeFilm() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    changed_.notify_all();
    for (auto& worker : workers_) if (worker.joinable()) worker.join();
}

lg::Image WelcomeFilm::decodeFrame(int index) const {
    auto image = decode_(std::span(bytes_).subspan(offsets_[index], offsets_[index + 1] - offsets_[index]));
    return image.width() == 1440 && image.height() == 810 ? image : lg::Image{};
}

lg::Image WelcomeFilm::frame(float seconds) {
    std::lock_guard lock(mutex_);
    const int target = std::clamp(int(seconds * fps), 0, frames - 1);
    if (target > wanted_) {
        wanted_ = target;
        next_ = std::max(next_, target);
        changed_.notify_all();
    }
    // The workers can finish out of order. Present the latest available
    // frame and release older pixels, even after a suspended window resumes.
    for (int i = shown_ + 1; i <= wanted_; ++i) {
        if (!ready_[i]) continue;
        current_ = std::move(ready_[i]);
        shown_ = i;
    }
    return current_;
}

} // namespace safarium
