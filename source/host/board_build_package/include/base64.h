#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace base64 {

inline std::string encode(const std::vector<uint8_t>& data) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        uint32_t val = (static_cast<uint32_t>(data[i]) << 16) |
                       (static_cast<uint32_t>(data[i + 1]) << 8) |
                       static_cast<uint32_t>(data[i + 2]);
        i += 3;
        out.push_back(table[(val >> 18) & 0x3F]);
        out.push_back(table[(val >> 12) & 0x3F]);
        out.push_back(table[(val >> 6) & 0x3F]);
        out.push_back(table[val & 0x3F]);
    }
    size_t rem = data.size() - i;
    if (rem == 1) {
        uint32_t val = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(table[(val >> 18) & 0x3F]);
        out.push_back(table[(val >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        uint32_t val = (static_cast<uint32_t>(data[i]) << 16) |
                       (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(table[(val >> 18) & 0x3F]);
        out.push_back(table[(val >> 12) & 0x3F]);
        out.push_back(table[(val >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

inline uint8_t decode_char(char c) {
    if (c >= 'A' && c <= 'Z') return static_cast<uint8_t>(c - 'A');
    if (c >= 'a' && c <= 'z') return static_cast<uint8_t>(26 + (c - 'a'));
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(52 + (c - '0'));
    if (c == '+') return 62;
    if (c == '/') return 63;
    return 0xFF;
}

inline std::vector<uint8_t> decode(const std::string& input) {
    if (input.size() % 4 != 0) throw std::invalid_argument("invalid base64 length");
    size_t padding = 0;
    if (!input.empty()) {
        if (input[input.size() - 1] == '=') ++padding;
        if (input[input.size() - 2] == '=') ++padding;
    }
    std::vector<uint8_t> out;
    out.reserve(((input.size() / 4) * 3) - padding);
    for (size_t i = 0; i < input.size(); i += 4) {
        uint8_t c0 = decode_char(input[i]);
        uint8_t c1 = decode_char(input[i + 1]);
        uint8_t c2 = input[i + 2] == '=' ? 0 : decode_char(input[i + 2]);
        uint8_t c3 = input[i + 3] == '=' ? 0 : decode_char(input[i + 3]);
        if (c0 == 0xFF || c1 == 0xFF || (input[i + 2] != '=' && c2 == 0xFF) ||
            (input[i + 3] != '=' && c3 == 0xFF)) {
            throw std::invalid_argument("invalid base64 character");
        }
        uint32_t val = (c0 << 18) | (c1 << 12) | (c2 << 6) | c3;
        out.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
        if (input[i + 2] != '=') {
            out.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
        }
        if (input[i + 3] != '=') {
            out.push_back(static_cast<uint8_t>(val & 0xFF));
        }
    }
    return out;
}

} // namespace base64
