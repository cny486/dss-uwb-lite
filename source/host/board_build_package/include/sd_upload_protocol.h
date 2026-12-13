#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sdproto {

constexpr uint8_t kVersion = 1;
constexpr uint16_t kHeaderLength = 24;
constexpr uint32_t kMaxPayloadLength = 16u * 1024u * 1024u;

enum class FrameType : uint8_t {
  UploadRequest = 0x01,
  ManifestInfo = 0x02,
  UploadReady = 0x03,
  DataPacket = 0x04,
  MissingRequest = 0x05,
  RetransmitAck = 0x06,
  Complete = 0x07,
  CompleteAck = 0x08,
  Cancel = 0x09,
  Status = 0x0A,
  Error = 0x0B,
};

enum class ExtractResult {
  NeedMore,
  Frame,
  Invalid,
  NotProtocol,
};

struct Header {
  FrameType type{FrameType::Error};
  uint32_t payload_length{0};
  uint32_t transfer_id{0};
  uint32_t sequence{0};
  uint16_t flags{0};
};

struct Frame {
  Header header;
  std::vector<uint8_t> payload;
};

uint16_t crc16_ccitt(const uint8_t* data, size_t length);
uint32_t crc32(const uint8_t* data, size_t length);
uint32_t crc32_begin();
void crc32_update(uint32_t* state, const uint8_t* data, size_t length);
uint32_t crc32_finish(uint32_t state);

std::vector<uint8_t> build_frame(FrameType type,
                                 uint32_t transfer_id,
                                 uint32_t sequence,
                                 const std::vector<uint8_t>& payload,
                                 uint16_t flags = 0);

ExtractResult try_extract_frame(std::vector<uint8_t>& buffer,
                                Frame* frame,
                                std::string* error = nullptr);

uint32_t read_be_u32(const uint8_t* data);
uint64_t read_be_u64(const uint8_t* data);
uint16_t read_be_u16(const uint8_t* data);
void append_be_u16(std::vector<uint8_t>* out, uint16_t value);
void append_be_u32(std::vector<uint8_t>* out, uint32_t value);
void append_be_u64(std::vector<uint8_t>* out, uint64_t value);

} // namespace sdproto
