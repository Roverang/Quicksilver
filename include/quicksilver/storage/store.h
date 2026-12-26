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
#include "quicksilver/storage/mutation_listener.h"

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

    // Reports all further changes to `listener`, which must outlive the store or
    // be replaced. nullptr stops reporting.
    void set_listener(MutationListener* listener) { listener_ = listener; }

    // Returns nullptr if absent. The pointer is valid until the next call.
    const std::string* get(std::string_view key);
    // Inserts or overwrites. The key expires after ttl_ms, or never if that is
    // kNoExpiration; any earlier deadline is discarded either way. Requires
    // 0 < ttl_ms <= kMaxTtlMs or kNoExpiration.
    void set(std::string key, std::string value, std::int64_t ttl_ms = kNoExpiration);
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

    // Finds a key that has not expired, reclaiming it if it has. Operations that
    // need the time themselves pass it as `now`, so that a key cannot expire
    // halfway through. Otherwise the clock is read only if the key has a deadline.
    Entry* find_live(std::string_view key, std::optional<std::int64_t> now = std::nullopt);
    // Reports the removal, then removes the entry from every structure. The only
    // place that destroys entries.
    void destroy(Entry& entry, EraseReason reason);

    Clock clock_;
    MutationListener* listener_ = nullptr;
    HashTable table_;
    ExpirationHeap expirations_;  // Refers to entries of table_.
};

}  // namespace quicksilver
