#pragma once
#include <vector>
#include <string>
#include <cstdint>

namespace uuidproto {
std::vector<uint8_t> build_request_at_eat();
// AT-style NTP request: 'AT+\x00' + 'NTP' + 8*0x00 + 'EAT'
std::vector<uint8_t> build_ntp_request_at_eat();

// Decode a printable UUID text from the 32-byte UUID payload hex string.
// Returns empty when the payload is not a text UUID.
std::string decode_display_text(const std::string& full_hex);

// Extract the display serial used by the UI/backend from a printable UUID text.
// Accepts either "xxxx-000224" style text or a bare six-digit serial.
std::string extract_suffix6_from_display_text(std::string text);

// Try parse UUID reply (expected 39 bytes):
// [0..3]  'UUID'
// [4..35] 32-byte UUID raw
// [36..38] 'EST' or 'EOF' or 'EAT'
// On success: returns true, fills full_hex (64 hex chars) and suffix6 (last 6 hex chars, upper-case).
// If display_text_out is provided and the UUID payload is printable ASCII, it is filled too.
bool parse_reply(const uint8_t* data, size_t len, std::string& full_hex, std::string& suffix6, std::string* display_text_out = nullptr);
}
