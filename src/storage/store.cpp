#include "quicksilver/storage/store.h"

#include <utility>

namespace quicksilver {

const std::string* Store::get(std::string_view key) {
    const HashTable::Entry* entry = table_.find(key);
    return entry == nullptr ? nullptr : &entry->value;
}

void Store::set(std::string key, std::string value) {
    table_.insert_or_assign(std::move(key), std::move(value));
}

bool Store::erase(std::string_view key) { return table_.erase(key); }

}  // namespace quicksilver
