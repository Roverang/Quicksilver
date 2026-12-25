#include "quicksilver/storage/store.h"

#include <utility>

namespace quicksilver {

const std::string* Store::get(std::string_view key) { return table_.find(key); }

void Store::set(std::string key, std::string value) {
    table_.insert_or_assign(std::move(key), std::move(value));
}

bool Store::erase(std::string_view key) { return table_.erase(key); }

}  // namespace quicksilver
