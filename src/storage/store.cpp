#include "quicksilver/storage/store.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace quicksilver {

HashTable::Entry* Store::find_live(std::string_view key, std::optional<std::int64_t> now) {
    Entry* entry = table_.find(key);
    if (entry != nullptr && ExpirationHeap::contains(*entry) &&
        expirations_.deadline(*entry) <= (now ? *now : clock_())) {
        destroy(*entry, EraseReason::kExpired);
        return nullptr;
    }
    return entry;
}

void Store::destroy(Entry& entry, EraseReason reason) {
    if (listener_ != nullptr) {
        listener_->on_erase(entry.key, reason);
    }
    expirations_.remove(entry);
    table_.erase(&entry);
}

const std::string* Store::get(std::string_view key) {
    const Entry* entry = find_live(key);
    return entry == nullptr ? nullptr : &entry->value;
}

void Store::set(std::string key, std::string value, std::int64_t ttl_ms) {
    assert(ttl_ms == kNoExpiration || (ttl_ms > 0 && ttl_ms <= kMaxTtlMs));
    const std::int64_t now = clock_();
    if (listener_ != nullptr) {
        listener_->on_set(key, value, ttl_ms);
    }
    Entry* entry = table_.insert_or_assign(std::move(key), std::move(value)).first;
    if (ttl_ms == kNoExpiration) {
        expirations_.remove(*entry);
    } else {
        expirations_.set(*entry, now + ttl_ms);
    }
}

bool Store::erase(std::string_view key) {
    Entry* entry = find_live(key);
    if (entry == nullptr) {
        return false;
    }
    destroy(*entry, EraseReason::kCommand);
    return true;
}

bool Store::expire(std::string_view key, std::int64_t ttl_ms) {
    assert(ttl_ms <= kMaxTtlMs);
    const std::int64_t now = clock_();
    Entry* entry = find_live(key, now);
    if (entry == nullptr) {
        return false;
    }
    if (ttl_ms <= 0) {
        destroy(*entry, EraseReason::kCommand);
        return true;
    }
    if (listener_ != nullptr) {
        listener_->on_expire(key, ttl_ms);
    }
    expirations_.set(*entry, now + ttl_ms);
    return true;
}

std::int64_t Store::ttl_ms(std::string_view key) {
    const std::int64_t now = clock_();
    const Entry* entry = find_live(key, now);
    if (entry == nullptr) {
        return kNoKey;
    }
    return ExpirationHeap::contains(*entry) ? expirations_.deadline(*entry) - now : kNoExpiration;
}

std::size_t Store::remove_expired(std::size_t limit) {
    if (expirations_.empty()) {
        return 0;
    }
    const std::int64_t now = clock_();
    std::size_t removed = 0;
    while (removed < limit && !expirations_.empty() &&
           expirations_.deadline(expirations_.top()) <= now) {
        destroy(expirations_.top(), EraseReason::kExpired);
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
