#pragma once

#include "quicksilver/storage/hash_table.h"

namespace quicksilver {

// Doubly linked list of entries ordered from most to least recently used.
//
// The links are stored in the entries, so every operation is O(1) and none
// allocates. The list does not own entries. An entry must be removed before it is
// destroyed.
class LruList {
public:
    using Entry = HashTable::Entry;

    // Adds an entry that is not in the list as the most recently used one.
    void add(Entry& entry);
    // Makes an entry of the list the most recently used one.
    void touch(Entry& entry);
    // Removes an entry of the list.
    void remove(Entry& entry);

    // The least recently used entry, or nullptr if the list is empty.
    Entry* oldest() const { return oldest_; }

private:
    Entry* newest_ = nullptr;
    Entry* oldest_ = nullptr;
};

}  // namespace quicksilver
