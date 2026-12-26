#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "quicksilver/storage/hash_table.h"

namespace quicksilver {

// Binary min-heap of entries ordered by deadline.
//
// Each entry stores its own position in the heap (Entry::heap_index), so its
// deadline can be read in O(1) and changed or removed in O(log n). An entry
// therefore has at most one node, and never an outdated one that would have to be
// recognized and skipped later.
//
// The heap does not own entries. An entry must be removed before it is destroyed.
class ExpirationHeap {
public:
    using Entry = HashTable::Entry;

    static bool contains(const Entry& entry) { return entry.heap_index != Entry::kNotInHeap; }

    // Adds the entry, or changes its deadline if it is already present.
    void set(Entry& entry, std::int64_t deadline);
    // Does nothing if the entry is not present.
    void remove(Entry& entry);
    // Requires contains(entry).
    std::int64_t deadline(const Entry& entry) const { return nodes_[entry.heap_index].deadline; }

    bool empty() const { return nodes_.empty(); }
    std::size_t size() const { return nodes_.size(); }
    // Bytes allocated, including spare capacity.
    std::size_t capacity_bytes() const { return nodes_.capacity() * sizeof(Node); }
    // The entry with the earliest deadline. Requires !empty().
    Entry& top() const { return *nodes_.front().entry; }

private:
    struct Node {
        std::int64_t deadline;
        Entry* entry;
    };

    // Stores the node and records its position in its entry.
    void place(std::size_t index, Node node);
    // Moves the node at `index` up or down to where it belongs.
    void restore(std::size_t index);
    // Gives back memory after many removals.
    void release_spare_capacity();

    std::vector<Node> nodes_;
};

}  // namespace quicksilver
