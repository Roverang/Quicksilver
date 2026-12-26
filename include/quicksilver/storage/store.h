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
#include "quicksilver/storage/lru_list.h"
#include "quicksilver/storage/mutation_listener.h"

namespace quicksilver {

struct StoreStats {
    std::size_t max_memory = 0;       // 0 if unlimited.
    std::size_t dataset_bytes = 0;    // Limited by max_memory.
    std::size_t index_bytes = 0;      // Bucket and heap arrays. Not limited.
    std::size_t keys = 0;             // Includes expired keys not yet reclaimed.
    std::size_t expiring_keys = 0;    // Keys with a deadline.
    std::uint64_t expired = 0;        // Totals since startup.
    std::uint64_t evicted = 0;
    std::uint64_t rejected_writes = 0;
};

// The keyspace, including key expiration and eviction. Commands depend only on
// this interface.
//
// A key whose deadline has passed is never visible, whether or not its memory has
// been reclaimed. Reclaiming happens when the key is next accessed, or in
// remove_expired().
//
// With a memory limit, dataset_bytes never exceeds it. A write that needs room
// first reclaims expired keys, then evicts the least recently used ones. See
// docs/memory.md for what is counted.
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

    // A max_memory of 0 means unlimited.
    explicit Store(std::size_t max_memory = 0, Clock clock = monotonic_ms)
        : clock_(clock), max_memory_(max_memory) {}

    // Reports all further changes to `listener`, which must outlive the store or
    // be replaced. nullptr stops reporting.
    void set_listener(MutationListener* listener) { listener_ = listener; }

    // Bytes counted against the limit for one key: its entry and any separately
    // allocated key and value buffers.
    static std::size_t memory_cost(const std::string& key, const std::string& value);

    // Returns nullptr if absent. The pointer is valid until the next call. Counts
    // as a use of the key, as do set() and expire().
    const std::string* get(std::string_view key);
    // Inserts or overwrites. The key expires after ttl_ms, or never if that is
    // kNoExpiration; any earlier deadline is discarded either way. Requires
    // 0 < ttl_ms <= kMaxTtlMs or kNoExpiration.
    //
    // Returns false, changing and evicting nothing, if the key and value could not
    // fit within the limit even on their own.
    bool set(std::string key, std::string value, std::int64_t ttl_ms = kNoExpiration);
    // Returns whether the key existed.
    bool erase(std::string_view key);

    // Sets or replaces the time to live. Zero or less deletes the key at once.
    // Returns whether the key existed. Requires ttl_ms <= kMaxTtlMs.
    bool expire(std::string_view key, std::int64_t ttl_ms);
    // Remaining time to live, kNoExpiration or kNoKey. Not a use of the key.
    std::int64_t ttl_ms(std::string_view key);

    // Ends the logical operation that the changes since the last call belong to.
    // Must be called after every command.
    void finish_operation();

    // Reclaims up to `limit` expired keys, earliest deadline first, and returns
    // how many were reclaimed. Each is an operation of its own.
    std::size_t remove_expired(std::size_t limit);
    // Time until the earliest deadline: 0 if it has passed, nullopt if no key has
    // one.
    std::optional<std::int64_t> ms_until_next_expiration() const;

    // Recovery. These apply logged changes exactly as recorded: nothing is reported,
    // evicted, or reclaimed because its deadline has passed. A key may be restored
    // with a past deadline, since a later record may extend it; if none does, it is
    // invisible to clients as usual. Deadlines are in terms of this store's clock.
    void restore_set(std::string key, std::string value, std::optional<std::int64_t> deadline);
    // These return false if the key does not exist.
    bool restore_expire(std::string_view key, std::int64_t deadline);
    bool restore_erase(std::string_view key);
    // Removes keys until the limit is respected, which it may not be if it was
    // lowered since the log was written. Each removal is reported as an operation.
    void enforce_limit();

    // Includes expired keys that have not been reclaimed yet.
    std::size_t size() const { return table_.size(); }
    StoreStats stats() const;

private:
    using Entry = HashTable::Entry;

    // Finds a key that has not expired, reclaiming it if it has. Operations that
    // need the time themselves pass it as `now`, so that a key cannot expire
    // halfway through. Otherwise the clock is read only if the key has a deadline.
    Entry* find_live(std::string_view key, std::optional<std::int64_t> now = std::nullopt);
    // Reports and counts the removal, then discards the entry.
    void destroy(Entry& entry, EraseReason reason);
    // Unlinks the entry from every structure and destroys it.
    void discard(Entry& entry);
    // Inserts or overwrites and updates the accounting and the LRU list.
    Entry& store_value(Entry* existing, std::string key, std::string value);
    // Removes the key that should go first: one whose deadline has passed, or else
    // the least recently used one.
    void remove_one(std::int64_t now);
    // Removes keys until `target` can be given the cost `new_cost` within the
    // limit. `target` is nullptr for a new key; otherwise it must be the most
    // recently used entry and is never removed. Requires new_cost <= max_memory_.
    void make_room(const Entry* target, std::size_t new_cost, std::int64_t now);

    Clock clock_;
    MutationListener* listener_ = nullptr;
    HashTable table_;
    ExpirationHeap expirations_;  // Refers to entries of table_.
    LruList lru_;                 // Contains every entry of table_.

    std::size_t max_memory_;
    std::size_t dataset_bytes_ = 0;  // Sum of memory_cost() over all entries.
    std::uint64_t expired_ = 0;
    std::uint64_t evicted_ = 0;
    std::uint64_t rejected_writes_ = 0;
};

}  // namespace quicksilver
