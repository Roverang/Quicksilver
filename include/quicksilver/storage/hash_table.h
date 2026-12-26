#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "quicksilver/storage/siphash.h"

namespace quicksilver {

// Hash table from string to string with separate chaining and incremental
// rehashing.
//
// Resizing allocates a second bucket array and then moves entries a few at a
// time as later operations run, so no single operation pays for moving the whole
// table. While that is in progress an entry lives in exactly one of the two
// arrays: new entries go to the current one, and searches check both.
//
// Expected cost of find, insert_or_assign and erase is O(1) plus hashing and
// comparing the key. The worst case is O(n), if every key collides.
//
// The table owns its entries. Not thread-safe.
class HashTable {
public:
    using HashFunction = std::uint64_t (*)(std::string_view, const HashSeed&);

    static constexpr std::size_t kMinBuckets = 16;  // A power of two.

    // Entries never move in memory: a pointer to one stays valid until that key is
    // erased or the table is destroyed.
    struct Entry {
        Entry* next;         // Used by the table only.
        std::uint64_t hash;  // Cached: avoids rehashing keys and most comparisons.
        const std::string key;
        std::string value;

        static constexpr std::size_t kNotInHeap = static_cast<std::size_t>(-1);
        std::size_t heap_index = kNotInHeap;  // Maintained by ExpirationHeap.
        Entry* newer = nullptr;               // Maintained by LruList.
        Entry* older = nullptr;               // Maintained by LruList.
    };

    // Tests pass their own hash function to force collisions.
    explicit HashTable(HashFunction hash = siphash24);
    ~HashTable();
    HashTable(const HashTable&) = delete;
    HashTable& operator=(const HashTable&) = delete;

    // Returns nullptr if absent. Not const, because lookups also advance a rehash.
    Entry* find(std::string_view key);

    // Returns the entry, and true if it was inserted or false if it already
    // existed and only its value was replaced.
    std::pair<Entry*, bool> insert_or_assign(std::string key, std::string value);

    // Returns whether the key existed.
    bool erase(std::string_view key);
    // Destroys an entry of this table without hashing its key again.
    void erase(Entry* entry);

    std::size_t size() const { return size_; }
    // Size of the current array, excluding one still being drained.
    std::size_t bucket_count() const { return current_.count; }
    // Bytes in bucket arrays, including one still being drained.
    std::size_t bucket_bytes() const {
        return (current_.count + draining_.count) * sizeof(Entry*);
    }
    bool rehashing() const { return draining_.count != 0; }

private:
    struct FreeDeleter {
        void operator()(Entry** p) const { std::free(p); }
    };

    // Owns the array of chain heads but not the entries. Count is 0 or a power
    // of two.
    struct Buckets {
        std::unique_ptr<Entry*[], FreeDeleter> heads;
        std::size_t count = 0;

        // Leaves `heads` null on allocation failure.
        static Buckets allocate(std::size_t count);
        Entry*& head_for(std::uint64_t hash) const {
            return heads[static_cast<std::size_t>(hash) & (count - 1)];
        }
        void delete_entries();
    };

    // Returns the pointer that refers to the matching entry (a chain head or
    // some entry's `next`), or nullptr if the key is absent.
    Entry** find_link(std::string_view key, std::uint64_t hash) const;

    // Unlinks and destroys the entry that `link` refers to.
    void erase_at(Entry** link);

    // Per-operation upkeep: continues a rehash, or starts one if needed.
    void maintain();
    void continue_rehash();
    void begin_rehash(std::size_t new_count);

    HashFunction hash_;
    HashSeed seed_;
    Buckets current_;
    Buckets draining_;            // Empty unless rehashing.
    std::size_t drain_index_ = 0;  // Buckets of draining_ below this are empty.
    std::size_t size_ = 0;
};

}  // namespace quicksilver
