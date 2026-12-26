#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quicksilver/storage/mutation_listener.h"

// The on-disk format of the write-ahead log, version 1. Pure functions on bytes;
// no file access. docs/persistence.md is the specification.
//
//   file   = file header, record*
//   record = record header, payload
//
// All integers are little-endian.
namespace quicksilver::wal {

// magic (8 bytes) | version u32 | CRC-32C of the preceding bytes u32
constexpr std::size_t kFileHeaderSize = 16;
constexpr std::uint32_t kVersion = 1;

std::string encode_file_header(std::uint32_t version = kVersion);

enum class FileHeaderStatus { kValid, kNotAWal, kUnsupportedVersion };
// Requires kFileHeaderSize bytes.
FileHeaderStatus check_file_header(std::string_view bytes);

// payload size u32 | CRC-32C of payload u32 | sequence u64 | CRC-32C of the
// preceding bytes u32
//
// The header has its own checksum so that the size can be trusted. Otherwise a
// damaged size could make the rest of the log look like one incomplete record, and
// be silently dropped.
constexpr std::size_t kRecordHeaderSize = 20;

// Far above what one command can produce.
constexpr std::size_t kMaxPayloadSize = 256 * 1024 * 1024;

struct RecordHeader {
    std::uint32_t payload_size;
    std::uint32_t payload_crc;
    std::uint64_t sequence;
};

// Writes kRecordHeaderSize bytes to `out`.
void encode_record_header(char* out, std::string_view payload, std::uint64_t sequence);
// Requires kRecordHeaderSize bytes. Returns nullopt if the checksum is wrong.
std::optional<RecordHeader> decode_record_header(std::string_view bytes);

// One change to the keyspace. A payload is one or more of them, all belonging to
// the same logical operation.
struct Change {
    enum class Type : std::uint8_t { kSet = 1, kExpire = 2, kErase = 3 };

    Type type;
    std::string_view key;
    std::string_view value;                       // kSet only.
    std::optional<std::int64_t> deadline_unix_ms;  // kSet, and always for kExpire.
    EraseReason reason = EraseReason::kCommand;    // kErase only; informational.
};

void encode_change(std::string& out, const Change& change);
// The changes refer to `payload`. Returns nullopt if it is malformed or empty.
std::optional<std::vector<Change>> decode_changes(std::string_view payload);

}  // namespace quicksilver::wal
