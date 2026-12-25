#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "quicksilver/storage/hash_table.h"

namespace quicksilver {

// The keyspace. Commands depend only on this interface, which will also own
// expiration and eviction.
class Store {
public:
    // Returns nullptr if absent. The pointer is valid until the next mutation.
    const std::string* get(std::string_view key);
    // Inserts or overwrites.
    void set(std::string key, std::string value);
    // Returns whether the key existed.
    bool erase(std::string_view key);
    std::size_t size() const { return table_.size(); }

private:
    HashTable table_;
};

}  // namespace quicksilver
