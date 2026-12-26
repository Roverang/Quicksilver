#include "quicksilver/persistence/wal_format.h"

#include <limits>
#include <type_traits>

#include "quicksilver/persistence/crc32c.h"

namespace quicksilver::wal {

namespace {

constexpr std::string_view kMagic = "QSILVWAL";

// Marks a kSet without expiration. Real deadlines are never this small.
constexpr std::int64_t kNoDeadline = std::numeric_limits<std::int64_t>::min();

template <typename Integer>
void store(char* out, Integer value) {
    auto bits = static_cast<std::make_unsigned_t<Integer>>(value);
    for (std::size_t i = 0; i < sizeof value; ++i) {
        out[i] = static_cast<char>(static_cast<unsigned char>(bits & 0xff));
        bits = static_cast<decltype(bits)>(bits >> 7 >> 1);  // Also valid for one byte.
    }
}

template <typename Integer>
Integer load(const char* in) {
    std::make_unsigned_t<Integer> bits = 0;
    for (std::size_t i = sizeof bits; i-- > 0;) {
        bits = static_cast<decltype(bits)>((bits << 7 << 1) | static_cast<unsigned char>(in[i]));
    }
    return static_cast<Integer>(bits);
}

template <typename Integer>
void append(std::string& out, Integer value) {
    char bytes[sizeof value];
    store(bytes, value);
    out.append(bytes, sizeof bytes);
}

// Takes values off the front of a payload. After running past the end, `ok` is
// false and all further results are empty.
struct Cursor {
    std::string_view rest;
    bool ok = true;

    std::string_view bytes(std::size_t count) {
        if (!ok || rest.size() < count) {
            ok = false;
            return {};
        }
        const std::string_view result = rest.substr(0, count);
        rest.remove_prefix(count);
        return result;
    }
    template <typename Integer>
    Integer integer() {
        const std::string_view raw = bytes(sizeof(Integer));
        return ok ? load<Integer>(raw.data()) : Integer{0};
    }
};

}  // namespace

std::string encode_file_header(std::uint32_t version) {
    std::string header(kMagic);
    append(header, version);
    append(header, crc32c(header));
    return header;
}

FileHeaderStatus check_file_header(std::string_view bytes) {
    if (bytes.substr(0, kMagic.size()) != kMagic ||
        load<std::uint32_t>(bytes.data() + 12) != crc32c(bytes.substr(0, 12))) {
        return FileHeaderStatus::kNotAWal;
    }
    return load<std::uint32_t>(bytes.data() + 8) == kVersion
               ? FileHeaderStatus::kValid
               : FileHeaderStatus::kUnsupportedVersion;
}

void encode_record_header(char* out, std::string_view payload, std::uint64_t sequence) {
    store(out, static_cast<std::uint32_t>(payload.size()));
    store(out + 4, crc32c(payload));
    store(out + 8, sequence);
    store(out + 16, crc32c(std::string_view(out, 16)));
}

std::optional<RecordHeader> decode_record_header(std::string_view bytes) {
    if (load<std::uint32_t>(bytes.data() + 16) != crc32c(bytes.substr(0, 16))) {
        return std::nullopt;
    }
    return RecordHeader{load<std::uint32_t>(bytes.data()), load<std::uint32_t>(bytes.data() + 4),
                        load<std::uint64_t>(bytes.data() + 8)};
}

// set    = 1 u8 | deadline i64 | key size u32 | value size u32 | key | value
// expire = 2 u8 | deadline i64 | key size u32 | key
// erase  = 3 u8 | reason u8    | key size u32 | key
void encode_change(std::string& out, const Change& change) {
    append(out, static_cast<std::uint8_t>(change.type));
    if (change.type == Change::Type::kErase) {
        append(out, static_cast<std::uint8_t>(change.reason));
    } else {
        append(out, change.deadline_unix_ms.value_or(kNoDeadline));
    }
    append(out, static_cast<std::uint32_t>(change.key.size()));
    if (change.type == Change::Type::kSet) {
        append(out, static_cast<std::uint32_t>(change.value.size()));
    }
    out.append(change.key);
    if (change.type == Change::Type::kSet) {
        out.append(change.value);
    }
}

std::optional<std::vector<Change>> decode_changes(std::string_view payload) {
    std::vector<Change> changes;
    Cursor in{payload};
    while (in.ok && !in.rest.empty()) {
        Change change{};
        const auto type = in.integer<std::uint8_t>();
        if (type < 1 || type > 3) {
            return std::nullopt;
        }
        change.type = static_cast<Change::Type>(type);
        if (change.type == Change::Type::kErase) {
            const auto reason = in.integer<std::uint8_t>();
            if (reason > static_cast<std::uint8_t>(EraseReason::kEvicted)) {
                return std::nullopt;
            }
            change.reason = static_cast<EraseReason>(reason);
        } else {
            const auto deadline = in.integer<std::int64_t>();
            if (deadline != kNoDeadline) {
                change.deadline_unix_ms = deadline;
            } else if (change.type == Change::Type::kExpire) {
                return std::nullopt;
            }
        }
        const auto key_size = in.integer<std::uint32_t>();
        const auto value_size =
            change.type == Change::Type::kSet ? in.integer<std::uint32_t>() : 0U;
        change.key = in.bytes(key_size);
        change.value = in.bytes(value_size);
        changes.push_back(change);
    }
    if (!in.ok || changes.empty()) {
        return std::nullopt;
    }
    return changes;
}

}  // namespace quicksilver::wal
