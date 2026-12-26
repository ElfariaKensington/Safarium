#pragma once
#include <cstdint>
#include <string>

namespace safarium {
std::string foldedBrowserText(const std::string& text);

// Inspect the first excluded byte so a character ending at the limit survives.
inline void truncateUtf8(std::string& text, size_t maxBytes) {
    if (text.size() <= maxBytes) return;
    while (maxBytes && (static_cast<unsigned char>(text[maxBytes]) & 0xc0) == 0x80) --maxBytes;
    text.resize(maxBytes);
}

inline bool appendScalar(std::string& text, uint32_t scalar) {
    if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return false;
    if (scalar < 0x80) text.push_back(char(scalar));
    else {
        if (scalar < 0x800) text.push_back(char(0xc0 | (scalar >> 6)));
        else {
            if (scalar < 0x10000) text.push_back(char(0xe0 | (scalar >> 12)));
            else {
                text.push_back(char(0xf0 | (scalar >> 18)));
                text.push_back(char(0x80 | ((scalar >> 12) & 63)));
            }
            text.push_back(char(0x80 | ((scalar >> 6) & 63)));
        }
        text.push_back(char(0x80 | (scalar & 63)));
    }
    return true;
}
} // namespace safarium
