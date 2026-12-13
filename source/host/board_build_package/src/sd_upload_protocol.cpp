#include "sd_upload_protocol.h"

#include <algorithm>

namespace sdproto {
namespace {
constexpr uint8_t kMagic0 = 'S';
constexpr uint8_t kMagic1 = 'D';
}

uint16_t crc16_ccitt(const uint8_t* data, size_t length) {
  uint16_t crc = 0xFFFFu;
  for (size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint16_t>(data[i]) << 8;
    for (int bit = 0; bit < 8; ++bit) {
      crc = static_cast<uint16_t>((crc & 0x8000u) ? (crc << 1) ^ 0x1021u : (crc << 1));
    }
  }
  return crc;
}

uint32_t crc32_begin() { return 0xFFFFFFFFu; }

void crc32_update(uint32_t* state, const uint8_t* data, size_t length) {
  if (!state || (!data && length != 0)) return;
  uint32_t crc = *state;
  for (size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint32_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u)));
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  *state = crc;
}

uint32_t crc32_finish(uint32_t state) { return ~state; }

uint32_t crc32(const uint8_t* data, size_t length) {
  uint32_t state = crc32_begin();
  crc32_update(&state, data, length);
  return crc32_finish(state);
}

uint16_t read_be_u16(const uint8_t* data) {
  return data ? static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) | data[1]) : 0;
}

uint32_t read_be_u32(const uint8_t* data) {
  if (!data) return 0;
  return (static_cast<uint32_t>(data[0]) << 24)
       | (static_cast<uint32_t>(data[1]) << 16)
       | (static_cast<uint32_t>(data[2]) << 8)
       | static_cast<uint32_t>(data[3]);
}

uint64_t read_be_u64(const uint8_t* data) {
  if (!data) return 0;
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) value = (value << 8) | data[i];
  return value;
}

void append_be_u16(std::vector<uint8_t>* out, uint16_t value) {
  if (!out) return;
  out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
  out->push_back(static_cast<uint8_t>(value & 0xFFu));
}

void append_be_u32(std::vector<uint8_t>* out, uint32_t value) {
  if (!out) return;
  out->push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
  out->push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
  out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
  out->push_back(static_cast<uint8_t>(value & 0xFFu));
}

void append_be_u64(std::vector<uint8_t>* out, uint64_t value) {
  if (!out) return;
  for (int i = 7; i >= 0; --i) out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
}

std::vector<uint8_t> build_frame(FrameType type,
                                 uint32_t transfer_id,
                                 uint32_t sequence,
                                 const std::vector<uint8_t>& payload,
                                 uint16_t flags) {
  std::vector<uint8_t> frame(kHeaderLength + payload.size(), 0);
  frame[0] = kMagic0;
  frame[1] = kMagic1;
  frame[2] = kVersion;
  frame[3] = static_cast<uint8_t>(type);
  frame[4] = static_cast<uint8_t>((kHeaderLength >> 8) & 0xFFu);
  frame[5] = static_cast<uint8_t>(kHeaderLength & 0xFFu);
  const uint32_t payload_length = static_cast<uint32_t>(payload.size());
  frame[6] = static_cast<uint8_t>((payload_length >> 24) & 0xFFu);
  frame[7] = static_cast<uint8_t>((payload_length >> 16) & 0xFFu);
  frame[8] = static_cast<uint8_t>((payload_length >> 8) & 0xFFu);
  frame[9] = static_cast<uint8_t>(payload_length & 0xFFu);
  frame[10] = static_cast<uint8_t>((transfer_id >> 24) & 0xFFu);
  frame[11] = static_cast<uint8_t>((transfer_id >> 16) & 0xFFu);
  frame[12] = static_cast<uint8_t>((transfer_id >> 8) & 0xFFu);
  frame[13] = static_cast<uint8_t>(transfer_id & 0xFFu);
  frame[14] = static_cast<uint8_t>((sequence >> 24) & 0xFFu);
  frame[15] = static_cast<uint8_t>((sequence >> 16) & 0xFFu);
  frame[16] = static_cast<uint8_t>((sequence >> 8) & 0xFFu);
  frame[17] = static_cast<uint8_t>(sequence & 0xFFu);
  frame[18] = static_cast<uint8_t>((flags >> 8) & 0xFFu);
  frame[19] = static_cast<uint8_t>(flags & 0xFFu);
  const uint16_t header_crc = crc16_ccitt(frame.data(), 20);
  frame[20] = static_cast<uint8_t>((header_crc >> 8) & 0xFFu);
  frame[21] = static_cast<uint8_t>(header_crc & 0xFFu);
  std::copy(payload.begin(), payload.end(), frame.begin() + kHeaderLength);
  return frame;
}

ExtractResult try_extract_frame(std::vector<uint8_t>& buffer,
                                Frame* frame,
                                std::string* error) {
  if (!frame) return ExtractResult::Invalid;
  frame->payload.clear();
  if (buffer.size() < 2) return ExtractResult::NeedMore;
  if (buffer[0] != kMagic0 || buffer[1] != kMagic1) return ExtractResult::NotProtocol;
  if (buffer.size() < kHeaderLength) return ExtractResult::NeedMore;
  const uint8_t version = buffer[2];
  const uint16_t header_length = read_be_u16(buffer.data() + 4);
  const uint32_t payload_length = read_be_u32(buffer.data() + 6);
  const uint8_t frame_type = buffer[3];
  const uint16_t expected_crc = read_be_u16(buffer.data() + 20);
  const uint16_t actual_crc = crc16_ccitt(buffer.data(), 20);
  if (version != kVersion || header_length != kHeaderLength
      || frame_type < static_cast<uint8_t>(FrameType::UploadRequest)
      || frame_type > static_cast<uint8_t>(FrameType::Error)
      || payload_length > kMaxPayloadLength || expected_crc != actual_crc) {
    if (error) *error = "invalid SD protocol header";
    buffer.erase(buffer.begin());
    return ExtractResult::Invalid;
  }
  const size_t frame_length = static_cast<size_t>(header_length) + payload_length;
  if (buffer.size() < frame_length) return ExtractResult::NeedMore;
  frame->header.type = static_cast<FrameType>(buffer[3]);
  frame->header.payload_length = payload_length;
  frame->header.transfer_id = read_be_u32(buffer.data() + 10);
  frame->header.sequence = read_be_u32(buffer.data() + 14);
  frame->header.flags = read_be_u16(buffer.data() + 18);
  frame->payload.assign(buffer.begin() + kHeaderLength, buffer.begin() + static_cast<std::ptrdiff_t>(frame_length));
  buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(frame_length));
  return ExtractResult::Frame;
}

} // namespace sdproto
