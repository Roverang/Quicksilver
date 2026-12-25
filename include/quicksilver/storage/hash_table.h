#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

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

    // Tests pass their own hash function to force collisions.
    explicit HashTable(HashFunction hash = siphash24);
    ~HashTable();
    HashTable(const HashTable&) = delete;
    HashTable& operator=(const HashTable&) = delete;

    // Returns nullptr if absent. Entries never move in memory, so the pointer
    // stays valid until that key is erased or the table is destroyed. Not const,
    // because lookups also advance a rehash.
    std::string* find(std::string_view key);

    // Returns true if the key was inserted, false if its value was replaced.
    bool insert_or_assign(std::string key, std::string value);

    // Returns whether the key existed.
    bool erase(std::string_view key);

    std::size_t size() const { return size_; }
    // Size of the current array, excluding one still being drained.
    std::size_t bucket_count() const { return current_.count; }
    bool rehashing() const { return draining_.count != 0; }

private:
    struct Entry {
        Entry* next;
        std::uint64_t hash;  // Cached: avoids rehashing keys and most comparisons.
        std::string key;
        std::string value;
    };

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
