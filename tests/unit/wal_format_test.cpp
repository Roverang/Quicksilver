#include "quicksilver/persistence/wal_format.h"

#include <gtest/gtest.h>

#include <random>
#include <string>

#include "quicksilver/persistence/crc32c.h"

namespace quicksilver::wal {
namespace {

using namespace std::string_literals;

TEST(Crc32c, MatchesPublishedVectors) {  // RFC 3720, appendix B.4.
    EXPECT_EQ(crc32c("123456789"), 0xe3069283U);
    EXPECT_EQ(crc32c(std::string(32, '\0')), 0x8a9136aaU);
    EXPECT_EQ(crc32c(std::string(32, '\xff')), 0x62a8ab43U);
    EXPECT_EQ(crc32c(""), 0U);
}

TEST(Crc32c, ImplementationsAgree) {  // Otherwise logs could not move between machines.
    EXPECT_EQ(crc32c_portable("123456789"), 0xe3069283U);
    std::mt19937 random(1);
    std::string data(300, '\0');
    for (char& c : data) {
        c = static_cast<char>(random());
    }
    for (std::size_t offset = 0; offset < 8; ++offset) {  // Every alignment and tail length.
        for (std::size_t size = 0; size + offset <= data.size(); ++size) {
            const std::string_view part = std::string_view(data).substr(offset, size);
            ASSERT_EQ(crc32c(part), crc32c_portable(part)) << offset << ", " << size;
        }
    }
}

TEST(WalFormat, FileHeader) {
    const std::string header = encode_file_header();
    ASSERT_EQ(header.size(), kFileHeaderSize);
    EXPECT_EQ(header.substr(0, 12), "QSILVWAL\x01\0\0\0"s) << "the format must stay stable";
    EXPECT_EQ(check_file_header(header), FileHeaderStatus::kValid);
    EXPECT_EQ(check_file_header(encode_file_header(2)), FileHeaderStatus::kUnsupportedVersion);
    for (std::size_t i = 0; i < header.size(); ++i) {
        std::string damaged = header;
        damaged[i] ^= 1;
        EXPECT_EQ(check_file_header(damaged), FileHeaderStatus::kNotAWal) << i;
    }
}

TEST(WalFormat, RecordHeaderDetectsAnyBitFlip) {
    char bytes[kRecordHeaderSize];
    encode_record_header(bytes, "payload", 0x0102030405060708ULL);
    const std::string header(bytes, sizeof bytes);
    const auto decoded = decode_record_header(header);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->payload_size, 7u);
    EXPECT_EQ(decoded->payload_crc, crc32c("payload"));
    EXPECT_EQ(decoded->sequence, 0x0102030405060708ULL);
    for (std::size_t bit = 0; bit < header.size() * 8; ++bit) {
        std::string damaged = header;
        damaged[bit / 8] = static_cast<char>(damaged[bit / 8] ^ (1 << (bit % 8)));
        EXPECT_FALSE(decode_record_header(damaged).has_value()) << bit;
    }
}

std::string sample_payload() {
    std::string payload;
    encode_change(payload, {Change::Type::kErase, "victim", {}, {}, EraseReason::kEvicted});
    encode_change(payload, {Change::Type::kSet, "k\0\r\n"s, "v\xff"s, 1234567890123});
    encode_change(payload, {Change::Type::kSet, "", "", std::nullopt});
    encode_change(payload, {Change::Type::kExpire, "e", {}, -5});
    return payload;
}

TEST(WalFormat, ChangesRoundTrip) {
    const std::string payload = sample_payload();
    const auto changes = decode_changes(payload);
    ASSERT_TRUE(changes.has_value());
    ASSERT_EQ(changes->size(), 4u);
    EXPECT_EQ((*changes)[0].type, Change::Type::kErase);
    EXPECT_EQ((*changes)[0].key, "victim");
    EXPECT_EQ((*changes)[0].reason, EraseReason::kEvicted);
    EXPECT_EQ((*changes)[1].key, "k\0\r\n"s);
    EXPECT_EQ((*changes)[1].value, "v\xff");
    EXPECT_EQ((*changes)[1].deadline_unix_ms, 1234567890123);
    EXPECT_EQ((*changes)[2].key, "");
    EXPECT_EQ((*changes)[2].deadline_unix_ms, std::nullopt);
    EXPECT_EQ((*changes)[3].type, Change::Type::kExpire);
    EXPECT_EQ((*changes)[3].deadline_unix_ms, -5);
}

TEST(WalFormat, EncodingIsStable) {
    std::string payload;
    encode_change(payload, {Change::Type::kSet, "k", "vv", 258});
    EXPECT_EQ(payload, "\x01\x02\x01\0\0\0\0\0\0\x01\0\0\0\x02\0\0\0kvv"s);
}

TEST(WalFormat, RejectsMalformedPayloads) {
    EXPECT_FALSE(decode_changes("").has_value());
    EXPECT_FALSE(decode_changes("\x04"s).has_value());
    EXPECT_FALSE(decode_changes("\x03\x09\0\0\0\0"s).has_value());
    const std::string payload = sample_payload();
    std::size_t accepted = 0;
    for (std::size_t size = 0; size < payload.size(); ++size) {
        accepted += decode_changes(payload.substr(0, size)).has_value() ? 1 : 0;
    }
    EXPECT_EQ(accepted, 3u) << "only cuts between changes are well formed";

    std::mt19937 rng(6);  // Arbitrary bytes must never read out of bounds.
    for (int i = 0; i < 20000; ++i) {
        std::string damaged = payload;
        for (int flips = 0; flips < 3; ++flips) {
            damaged[rng() % damaged.size()] = static_cast<char>(rng());
        }
        decode_changes(damaged);
    }
}

}  // namespace
}  // namespace quicksilver::wal
