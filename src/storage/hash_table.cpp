#include "quicksilver/storage/hash_table.h"

#include <cassert>
#include <new>
#include <utility>

namespace quicksilver {

namespace {

// Units of rehash work per operation; a unit moves one entry or skips one empty
// bucket. Draining an array of n buckets takes at most n + (entries) units.
//
// Growth starts just above n entries, so it needs about 2n units, or n/4
// operations, while the next growth is n insertions away. Shrinking by half
// starts below n/8 entries and needs under n/7 operations, while growth is 3n/8
// insertions away. A rehash therefore always ends before growth is needed again,
// and two arrays are enough.
constexpr int kRehashUnitsPerOperation = 8;

// Shrink when below 1/8 full. Halving leaves the table at most 1/4 full, far
// from the growth threshold, so alternating inserts and erases cannot thrash.
constexpr std::size_t kShrinkDivisor = 8;

}  // namespace

HashTable::Buckets HashTable::Buckets::allocate(std::size_t count) {
    // calloc rather than a zeroing loop: large blocks come from the kernel
    // already zeroed, so starting a rehash does not touch the whole array.
    Buckets buckets;
    buckets.heads.reset(static_cast<Entry**>(std::calloc(count, sizeof(Entry*))));
    buckets.count = buckets.heads ? count : 0;
    return buckets;
}

void HashTable::Buckets::delete_entries() {
    for (std::size_t i = 0; i < count; ++i) {
        Entry* entry = heads[i];
        while (entry != nullptr) {
            delete std::exchange(entry, entry->next);
        }
        heads[i] = nullptr;
    }
}

HashTable::HashTable(HashFunction hash)
    : hash_(hash), seed_(HashSeed::random()), current_(Buckets::allocate(kMinBuckets)) {
    if (!current_.heads) {
        throw std::bad_alloc();
    }
}

HashTable::~HashTable() {
    current_.delete_entries();
    draining_.delete_entries();
}

HashTable::Entry** HashTable::find_link(std::string_view key, std::uint64_t hash) const {
    for (const Buckets* buckets : {&current_, &draining_}) {
        if (buckets->count == 0) {
            continue;
        }
        for (Entry** link = &buckets->head_for(hash); *link != nullptr; link = &(*link)->next) {
            if ((*link)->hash == hash && (*link)->key == key) {
                return link;
            }
        }
    }
    return nullptr;
}

HashTable::Entry* HashTable::find(std::string_view key) {
    maintain();
    Entry** link = find_link(key, hash_(key, seed_));
    return link == nullptr ? nullptr : *link;
}

std::pair<HashTable::Entry*, bool> HashTable::insert_or_assign(std::string key, std::string value) {
    maintain();
    const std::uint64_t hash = hash_(key, seed_);
    if (Entry** link = find_link(key, hash)) {
        // Not a move assignment: that would keep the old buffer if the new value is
        // short enough to be stored inline. `value` takes it away instead.
        (*link)->value.swap(value);
        return {*link, false};
    }
    Entry*& head = current_.head_for(hash);
    head = new Entry{head, hash, std::move(key), std::move(value)};
    ++size_;
    return {head, true};
}

bool HashTable::erase(std::string_view key) {
    maintain();
    Entry** link = find_link(key, hash_(key, seed_));
    if (link == nullptr) {
        return false;
    }
    erase_at(link);
    return true;
}

void HashTable::erase(Entry* entry) {
    maintain();
    for (const Buckets* buckets : {&current_, &draining_}) {
        if (buckets->count == 0) {
            continue;
        }
        for (Entry** link = &buckets->head_for(entry->hash); *link != nullptr;
             link = &(*link)->next) {
            if (*link == entry) {
                erase_at(link);
                return;
            }
        }
    }
    assert(false && "entry does not belong to this table");
}

void HashTable::erase_at(Entry** link) {
    Entry* entry = *link;
    *link = entry->next;
    delete entry;
    --size_;
}

void HashTable::maintain() {
    if (rehashing()) {
        continue_rehash();
    } else if (size_ > current_.count) {
        begin_rehash(current_.count * 2);
    } else if (current_.count > kMinBuckets && size_ < current_.count / kShrinkDivisor) {
        begin_rehash(current_.count / 2);
    }
}

void HashTable::begin_rehash(std::size_t new_count) {
    Buckets fresh = Buckets::allocate(new_count);
    if (!fresh.heads) {
        return;  // Still correct at the old size, only slower. Retried later.
    }
    draining_ = std::exchange(current_, std::move(fresh));
    drain_index_ = 0;
}

void HashTable::continue_rehash() {
    // Moves single entries rather than whole buckets, so that one long chain
    // cannot make an operation slow.
    for (int unit = 0; unit < kRehashUnitsPerOperation; ++unit) {
        Entry*& source = draining_.heads[drain_index_];
        if (source != nullptr) {
            Entry* entry = source;
            source = entry->next;
            Entry*& target = current_.head_for(entry->hash);
            entry->next = target;
            target = entry;
        } else if (++drain_index_ == draining_.count) {
            draining_ = Buckets();
            return;
        }
    }
}

}  // namespace quicksilver
