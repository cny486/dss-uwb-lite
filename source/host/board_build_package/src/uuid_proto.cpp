#include "uuid_proto.h"
#include <algorithm>
#include <cctype>
#include <sstream>
#include <iomanip>
#include <string.h>
#include <cstdint>
#include <cstdio>

namespace uuidproto {

static inline std::string to_hex(const uint8_t* p, size_t n){
    std::ostringstream oss; oss<<std::uppercase<<std::hex<<std::setfill('0');
    for (size_t i=0;i<n;++i) oss<<std::setw(2)<<(int)p[i];
    return oss.str();
}

std::string extract_suffix6_from_display_text(std::string text){
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.erase(text.begin());
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    if (text.size() < 6) return std::string();
    const size_t start = text.size() - 6;
    for (size_t i = start; i < text.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) return std::string();
    }
    if (start > 0 && text[start - 1] != '-') return std::string();
    return text.substr(start);
}

static std::string decode_display_text_from_bytes(const uint8_t* p, size_t n){
    if (!p || n == 0) return std::string();
    // Some status/UUID frames use a printable name padded with trailing NULs.
    // Accept this only when the entire suffix is padding, not binary digits.
    size_t textEnd = 0;
    while (textEnd < n && p[textEnd] >= 0x20 && p[textEnd] <= 0x7E) ++textEnd;
    if (textEnd > 0 && std::all_of(p + textEnd, p + n, [](uint8_t ch) { return ch == 0; }))
        return std::string(reinterpret_cast<const char*>(p), textEnd);
    // Display UUID packets keep the textual prefix in the first 29 bytes and
    // pack the six-digit serial into the final three bytes.  Decode those
    // three bytes as a six-digit hex/BCD suffix; decoding them as three
    // individual numeric bytes changes 000300 (00 03 00) into 000030.
    if (n == 32 && p[26] <= 0x09 && p[27] <= 0x09 && p[28] <= 0x09 &&
        ((p[29] >> 4) <= 0x09) && ((p[29] & 0x0F) <= 0x09) &&
        ((p[30] >> 4) <= 0x09) && ((p[30] & 0x0F) <= 0x09) &&
        ((p[31] >> 4) <= 0x09) && ((p[31] & 0x0F) <= 0x09)) {
        std::string prefix;
        prefix.reserve(29);
        size_t start = 0;
        while (start < 29 && p[start] == 0x00) ++start;
        for (size_t i = start; i < 29; ++i) {
            const uint8_t ch = p[i];
            if (ch <= 0x09) prefix.push_back(static_cast<char>('0' + ch));
            else if (ch >= 0x20 && ch <= 0x7E) prefix.push_back(static_cast<char>(ch));
            else return std::string();
        }
        if (prefix.size() >= 3 && prefix[prefix.size() - 1] >= '0' && prefix[prefix.size() - 1] <= '9' &&
            prefix[prefix.size() - 2] >= '0' && prefix[prefix.size() - 2] <= '9' &&
            prefix[prefix.size() - 3] >= '0' && prefix[prefix.size() - 3] <= '9') {
            prefix.resize(prefix.size() - 3);
            char suffix[7]{};
            std::snprintf(suffix, sizeof(suffix), "%02X%02X%02X", p[29], p[30], p[31]);
            prefix += suffix;
            return prefix;
        }
    }
    size_t start = 0;
    while (start < n && p[start] == 0x00) ++start;
    if (start >= n) return std::string();

    std::string text;
    text.reserve(n - start);
    for (size_t i = start; i < n; ++i) {
        const uint8_t ch = p[i];
        if (ch <= 0x09) {
            text.push_back(static_cast<char>('0' + ch));
            continue;
        }
        if (ch < 0x20 || ch > 0x7E) return std::string();
        text.push_back(static_cast<char>(ch));
    }
    if (text.empty()) return std::string();
    return text;
}

std::string decode_display_text(const std::string& full_hex){
    if (full_hex.size() != 64) return std::string();
    uint8_t bytes[32]{};
    for (size_t i = 0; i < 32; ++i) {
        const std::string token = full_hex.substr(i * 2, 2);
        char* end = nullptr;
        const unsigned long value = std::strtoul(token.c_str(), &end, 16);
        if (end != token.c_str() + token.size() || value > 0xFFul) return std::string();
        bytes[i] = static_cast<uint8_t>(value);
    }
    return decode_display_text_from_bytes(bytes, 32);
}

std::vector<uint8_t> build_request_at_eat(){
    std::vector<uint8_t> v; v.reserve(19);
    const uint8_t req[19] = {
        'A','T','+', 0x00,
        'U','U','I','D',
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        'E','A','T'
    };
    v.insert(v.end(), req, req+19);
    return v;
}

std::vector<uint8_t> build_ntp_request_at_eat(){
    std::vector<uint8_t> v; v.reserve(19);
    // Format: 'AT+' 0x00 'N' 'T' 'P' 0x00 (pad to 4) + 8x 0x00 + 'E''A''T'
    const uint8_t req[19] = {
        'A','T','+', 0x00,
        'N','T','P', 0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        'E','A','T'
    };
    v.insert(v.end(), req, req+19);
    return v;
}

bool parse_reply(const uint8_t* data, size_t len, std::string& full_hex, std::string& suffix6, std::string* display_text_out){
    if (!data || len < 39) return false;
    // allow extra bytes but pattern must start at 0
    if (!(data[0]=='U' && data[1]=='U' && data[2]=='I' && data[3]=='D')) return false;
    bool tail_ok = (data[36]=='E' && data[37]=='S' && data[38]=='T')
                || (data[36]=='E' && data[37]=='O' && data[38]=='F')
                || (data[36]=='E' && data[37]=='A' && data[38]=='T');
    if (!tail_ok) return false;
    full_hex = to_hex(data+4, 32);
    const std::string displayText = decode_display_text_from_bytes(data + 4, 32);
    const std::string displaySuffix = extract_suffix6_from_display_text(displayText);
    if (!displaySuffix.empty()) suffix6 = displaySuffix;
    else if (full_hex.size() >= 6) suffix6 = full_hex.substr(full_hex.size()-6);
    else suffix6 = full_hex; // fallback (unlikely)
    if (display_text_out) *display_text_out = displayText;
    return true;
}

} // namespace uuidproto
