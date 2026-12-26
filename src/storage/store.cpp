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

std::size_t Store::memory_cost(const std::string& key, const std::string& value) {
    // Short strings are stored inside the string object, i.e. inside the entry.
    // Capacity rather than size, because that is what is allocated. The extra byte
    // is the terminator that std::string always reserves.
    const auto buffer_bytes = [](const std::string& s) {
        static const std::size_t inline_capacity = std::string().capacity();
        return s.capacity() > inline_capacity ? s.capacity() + 1 : 0;
    };
    return sizeof(Entry) + buffer_bytes(key) + buffer_bytes(value);
}

void Store::destroy(Entry& entry, EraseReason reason) {
    if (listener_ != nullptr) {
        listener_->on_erase(entry.key, reason);
    }
    expired_ += reason == EraseReason::kExpired ? 1 : 0;
    evicted_ += reason == EraseReason::kEvicted ? 1 : 0;
    discard(entry);
}

void Store::discard(Entry& entry) {
    const std::size_t cost = memory_cost(entry.key, entry.value);
    assert(cost <= dataset_bytes_);
    dataset_bytes_ -= cost;
    lru_.remove(entry);
    expirations_.remove(entry);
    table_.erase(&entry);
}

void Store::remove_one(std::int64_t now) {
    if (!expirations_.empty() && expirations_.deadline(expirations_.top()) <= now) {
        destroy(expirations_.top(), EraseReason::kExpired);
    } else {
        destroy(*lru_.oldest(), EraseReason::kEvicted);
    }
}

void Store::make_room(const Entry* target, std::size_t new_cost, std::int64_t now) {
    const std::size_t old_cost = target == nullptr ? 0 : memory_cost(target->key, target->value);
    // Terminates: once only `target` is left, the sum is new_cost, which fits.
    while (dataset_bytes_ - old_cost + new_cost > max_memory_) {
        // The target is the newest entry and has not expired, so it is never chosen.
        remove_one(now);
    }
}

HashTable::Entry& Store::store_value(Entry* existing, std::string key, std::string value) {
    if (existing == nullptr) {
        Entry* entry = table_.insert_or_assign(std::move(key), std::move(value)).first;
        lru_.add(*entry);
        dataset_bytes_ += memory_cost(entry->key, entry->value);
        return *entry;
    }
    dataset_bytes_ -= memory_cost(existing->key, existing->value);
    existing->value.swap(value);  // `value` frees the old buffer.
    dataset_bytes_ += memory_cost(existing->key, existing->value);
    lru_.touch(*existing);
    return *existing;
}

const std::string* Store::get(std::string_view key) {
    Entry* entry = find_live(key);
    if (entry == nullptr) {
        return nullptr;
    }
    lru_.touch(*entry);
    return &entry->value;
}

bool Store::set(std::string key, std::string value, std::int64_t ttl_ms) {
    assert(ttl_ms == kNoExpiration || (ttl_ms > 0 && ttl_ms <= kMaxTtlMs));
    const std::int64_t now = clock_();
    Entry* entry = find_live(key, now);
    // An existing entry keeps its own copy of the key.
    const std::size_t new_cost = memory_cost(entry == nullptr ? key : entry->key, value);
    if (max_memory_ != 0) {
        if (new_cost > max_memory_) {
            ++rejected_writes_;
            return false;
        }
        if (entry != nullptr) {
            lru_.touch(*entry);
        }
        make_room(entry, new_cost, now);
    }

    if (listener_ != nullptr) {
        listener_->on_set(key, value, ttl_ms);
    }
    entry = &store_value(entry, std::move(key), std::move(value));
    if (ttl_ms == kNoExpiration) {
        expirations_.remove(*entry);
    } else {
        expirations_.set(*entry, now + ttl_ms);
    }
    return true;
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
    lru_.touch(*entry);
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
        finish_operation();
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

void Store::finish_operation() {
    if (listener_ != nullptr) {
        listener_->on_operation_end();
    }
}

void Store::restore_set(std::string key, std::string value,
                        std::optional<std::int64_t> deadline) {
    Entry* existing = table_.find(key);
    Entry& entry = store_value(existing, std::move(key), std::move(value));
    if (deadline) {
        expirations_.set(entry, *deadline);
    } else {
        expirations_.remove(entry);
    }
}

bool Store::restore_expire(std::string_view key, std::int64_t deadline) {
    Entry* entry = table_.find(key);
    if (entry == nullptr) {
        return false;
    }
    lru_.touch(*entry);
    expirations_.set(*entry, deadline);
    return true;
}

bool Store::restore_erase(std::string_view key) {
    Entry* entry = table_.find(key);
    if (entry == nullptr) {
        return false;
    }
    discard(*entry);
    return true;
}

void Store::enforce_limit() {
    const std::int64_t now = clock_();
    while (max_memory_ != 0 && dataset_bytes_ > max_memory_) {
        remove_one(now);
        finish_operation();
    }
}

StoreStats Store::stats() const {
    StoreStats stats;
    stats.max_memory = max_memory_;
    stats.dataset_bytes = dataset_bytes_;
    stats.index_bytes = table_.bucket_bytes() + expirations_.capacity_bytes();
    stats.keys = table_.size();
    stats.expiring_keys = expirations_.size();
    stats.expired = expired_;
    stats.evicted = evicted_;
    stats.rejected_writes = rejected_writes_;
    return stats;
}

}  // namespace quicksilver
