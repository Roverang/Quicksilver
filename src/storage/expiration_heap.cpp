#include "quicksilver/storage/expiration_heap.h"

namespace quicksilver {

void ExpirationHeap::set(Entry& entry, std::int64_t deadline) {
    if (contains(entry)) {
        nodes_[entry.heap_index].deadline = deadline;
    } else {
        nodes_.push_back({deadline, &entry});
        entry.heap_index = nodes_.size() - 1;
    }
    restore(entry.heap_index);
}

void ExpirationHeap::remove(Entry& entry) {
    if (!contains(entry)) {
        return;
    }
    const std::size_t hole = entry.heap_index;
    entry.heap_index = Entry::kNotInHeap;
    const Node last = nodes_.back();
    nodes_.pop_back();
    if (hole < nodes_.size()) {  // Otherwise the removed node was the last one.
        place(hole, last);
        restore(hole);
    }
}

void ExpirationHeap::place(std::size_t index, Node node) {
    nodes_[index] = node;
    node.entry->heap_index = index;
}

void ExpirationHeap::restore(std::size_t index) {
    const Node node = nodes_[index];
    while (index > 0) {
        const std::size_t parent = (index - 1) / 2;
        if (nodes_[parent].deadline <= node.deadline) {
            break;
        }
        place(index, nodes_[parent]);
        index = parent;
    }
    // If the node moved up, its new children are no earlier than its old parent
    // was, so this loop ends at once.
    for (;;) {
        std::size_t child = 2 * index + 1;
        if (child >= nodes_.size()) {
            break;
        }
        if (child + 1 < nodes_.size() && nodes_[child + 1].deadline < nodes_[child].deadline) {
            ++child;
        }
        if (node.deadline <= nodes_[child].deadline) {
            break;
        }
        place(index, nodes_[child]);
        index = child;
    }
    place(index, node);
}

}  // namespace quicksilver
