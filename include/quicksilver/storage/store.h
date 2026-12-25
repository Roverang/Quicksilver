#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "quicksilver/clock.h"
#include "quicksilver/storage/expiration_heap.h"
#include "quicksilver/storage/hash_table.h"

namespace quicksilver {

// The keyspace, including key expiration. Commands depend only on this interface.
//
// A key whose deadline has passed is never visible, whether or not its memory has
// been reclaimed. Reclaiming happens when the key is next accessed, or in
// remove_expired().
class Store {
public:
    // Returns the current time in milliseconds. Must never go backwards.
    using Clock = std::int64_t (*)();

    // Longest accepted time to live. Leaves enough room that adding it to the
    // current time cannot overflow, on this clock or on the wall clock.
    static constexpr std::int64_t kMaxTtlMs = std::numeric_limits<std::int64_t>::max() / 2;

    // Special results of ttl_ms().
    static constexpr std::int64_t kNoKey = -2;
    static constexpr std::int64_t kNoExpiration = -1;

    explicit Store(Clock clock = monotonic_ms) : clock_(clock) {}

    // Returns nullptr if absent. The pointer is valid until the next call.
    const std::string* get(std::string_view key);
    // Inserts or overwrites. The key will not expire, even if it had a deadline.
    void set(std::string key, std::string value);
    // As above, but expiring after ttl_ms. Requires 0 < ttl_ms <= kMaxTtlMs.
    void set(std::string key, std::string value, std::int64_t ttl_ms);
    // Returns whether the key existed.
    bool erase(std::string_view key);

    // Sets or replaces the time to live. Zero or less deletes the key at once.
    // Returns whether the key existed. Requires ttl_ms <= kMaxTtlMs.
    bool expire(std::string_view key, std::int64_t ttl_ms);
    // Remaining time to live, kNoExpiration or kNoKey.
    std::int64_t ttl_ms(std::string_view key);

    // Reclaims up to `limit` expired keys, earliest deadline first, and returns
    // how many were reclaimed.
    std::size_t remove_expired(std::size_t limit);
    // Time until the earliest deadline: 0 if it has passed, nullopt if no key has
    // one.
    std::optional<std::int64_t> ms_until_next_expiration() const;

    // Includes expired keys that have not been reclaimed yet.
    std::size_t size() const { return table_.size(); }

private:
    using Entry = HashTable::Entry;

    // Finds a key that has not expired, reclaiming it if it has.
    Entry* find_live(std::string_view key);
    // Removes the entry from the heap and the table.
    void destroy(Entry& entry);

    Clock clock_;
    HashTable table_;
    ExpirationHeap expirations_;  // Refers to entries of table_.
};

}  // namespace quicksilver
