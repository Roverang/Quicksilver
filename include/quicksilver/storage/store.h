#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

namespace quicksilver {

// The keyspace. Commands depend only on this interface.
//
// PHASE 1 PLACEHOLDER: backed by std::unordered_map so the network and protocol
// layers can be exercised end to end. Phase 2 replaces the backing container
// with Quicksilver's own incrementally rehashed hash table.
class Store {
public:
    // Returns nullptr if absent. The pointer is valid until the next mutation.
    const std::string* get(const std::string& key) const;
    // Inserts or overwrites.
    void set(std::string key, std::string value);
    // Returns whether the key existed.
    bool erase(const std::string& key);
    std::size_t size() const { return entries_.size(); }

private:
    std::unordered_map<std::string, std::string> entries_;
};

}  // namespace quicksilver
