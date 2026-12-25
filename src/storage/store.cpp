#include "quicksilver/storage/store.h"

#include <utility>

namespace quicksilver {

const std::string* Store::get(const std::string& key) const {
    const auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second;
}

void Store::set(std::string key, std::string value) {
    entries_.insert_or_assign(std::move(key), std::move(value));
}

bool Store::erase(const std::string& key) { return entries_.erase(key) > 0; }

}  // namespace quicksilver
