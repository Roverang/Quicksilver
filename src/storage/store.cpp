#include "quicksilver/storage/store.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace quicksilver {

HashTable::Entry* Store::find_live(std::string_view key) {
    Entry* entry = table_.find(key);
    if (entry != nullptr && ExpirationHeap::contains(*entry) &&
        expirations_.deadline(*entry) <= clock_()) {
        destroy(*entry);
        return nullptr;
    }
    return entry;
}

void Store::destroy(Entry& entry) {
    expirations_.remove(entry);
    table_.erase(&entry);
}

const std::string* Store::get(std::string_view key) {
    const Entry* entry = find_live(key);
    return entry == nullptr ? nullptr : &entry->value;
}

void Store::set(std::string key, std::string value) {
    Entry* entry = table_.insert_or_assign(std::move(key), std::move(value)).first;
    expirations_.remove(*entry);
}

void Store::set(std::string key, std::string value, std::int64_t ttl_ms) {
    assert(ttl_ms > 0 && ttl_ms <= kMaxTtlMs);
    Entry* entry = table_.insert_or_assign(std::move(key), std::move(value)).first;
    expirations_.set(*entry, clock_() + ttl_ms);
}

bool Store::erase(std::string_view key) {
    Entry* entry = find_live(key);
    if (entry == nullptr) {
        return false;
    }
    destroy(*entry);
    return true;
}

bool Store::expire(std::string_view key, std::int64_t ttl_ms) {
    assert(ttl_ms <= kMaxTtlMs);
    Entry* entry = find_live(key);
    if (entry == nullptr) {
        return false;
    }
    if (ttl_ms <= 0) {
        destroy(*entry);
    } else {
        expirations_.set(*entry, clock_() + ttl_ms);
    }
    return true;
}

std::int64_t Store::ttl_ms(std::string_view key) {
    const Entry* entry = find_live(key);
    if (entry == nullptr) {
        return kNoKey;
    }
    if (!ExpirationHeap::contains(*entry)) {
        return kNoExpiration;
    }
    // The deadline may pass between the check in find_live and this reading.
    return std::max<std::int64_t>(0, expirations_.deadline(*entry) - clock_());
}

std::size_t Store::remove_expired(std::size_t limit) {
    if (expirations_.empty()) {
        return 0;
    }
    const std::int64_t now = clock_();
    std::size_t removed = 0;
    while (removed < limit && !expirations_.empty() &&
           expirations_.deadline(expirations_.top()) <= now) {
        destroy(expirations_.top());
        ++removed;
    }
    return removed;
}

std::optional<std::int64_t> Store::ms_until_next_expiration() const {
    if (expirations_.empty()) {
        return std::nullopt;
    }
    return std::max<std::int64_t>(0, expirations_.deadline(expirations_.top()) - clock_());
}

}  // namespace quicksilver
