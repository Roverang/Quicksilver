#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "quicksilver/storage/store.h"

namespace quicksilver {
namespace {

std::int64_t g_now = 0;
std::int64_t fake_clock() { return g_now; }

// The cost of an entry whose key and value need no separate buffers.
const std::size_t kSmall = Store::memory_cost("k", "v");

// Applies reported mutations to a plain map, as recovery from a log would.
class Replica : public MutationListener {
public:
    struct Item {
        std::string value;
        std::int64_t deadline;  // Store::kNoExpiration if none.
        std::uint64_t last_use;
    };

    void on_set(std::string_view key, std::string_view value, std::int64_t ttl_ms) override {
        fail_if_requested();
        // A new node each time: assigning to the old string could keep its larger
        // buffer, and cost() depends on the capacity.
        items.erase(std::string(key));
        items.emplace(key, Item{std::string(value), deadline_after(ttl_ms), ++uses_});
    }
    void on_expire(std::string_view key, std::int64_t ttl_ms) override {
        fail_if_requested();
        items.at(std::string(key)).deadline = deadline_after(ttl_ms);
        use(std::string(key));
    }
    void on_erase(std::string_view key, EraseReason reason) override {
        fail_if_requested();
        const auto it = items.find(std::string(key));
        ASSERT_NE(it, items.end()) << key;
        if (reason == EraseReason::kEvicted) {
            evicted.push_back(it->first);
            // Expired keys must go before any valid key, and the least recently
            // used key before all others. The key being written counts as used.
            ASSERT_NE(it->first, being_written);
            for (const auto& [other, item] : items) {
                ASSERT_FALSE(is_expired(item)) << other << " was still there";
                if (other != being_written) {
                    ASSERT_LE(it->second.last_use, item.last_use) << other << " is older";
                }
            }
        }
        items.erase(it);
    }

    // Reads are not reported, so tests record them here.
    void use(const std::string& key) { items.at(key).last_use = ++uses_; }

    void on_operation_end() override {}

    static bool is_expired(const Item& item) {
        return item.deadline != Store::kNoExpiration && item.deadline <= g_now;
    }

    std::size_t cost() const {
        std::size_t total = 0;
        for (const auto& [key, item] : items) {
            total += Store::memory_cost(key, item.value);
        }
        return total;
    }

    std::map<std::string, Item> items;
    std::vector<std::string> evicted;
    std::string being_written;
    int calls_until_failure = -1;

private:
    std::uint64_t uses_ = 0;

    static std::int64_t deadline_after(std::int64_t ttl_ms) {
        return ttl_ms == Store::kNoExpiration ? ttl_ms : g_now + ttl_ms;
    }
    void fail_if_requested() {
        if (calls_until_failure >= 0 && calls_until_failure-- == 0) {
            throw std::runtime_error("log failure");
        }
    }
};

class EvictionTest : public testing::Test {
protected:
    void SetUp() override {
        g_now = 1000;
        store_.set_listener(&replica_);
    }

    // The store must agree with its own reports and stay within the limit.
    void check_consistency() {
        const StoreStats stats = store_.stats();
        ASSERT_EQ(stats.dataset_bytes, replica_.cost());
        ASSERT_LE(stats.dataset_bytes, stats.max_memory);
        ASSERT_EQ(stats.keys, replica_.items.size());
        ASSERT_EQ(stats.evicted, replica_.evicted.size());
    }

    Replica replica_;
    Store store_{10 * kSmall, fake_clock};
};

using Keys = std::vector<std::string>;

TEST_F(EvictionTest, CostCountsSeparateBuffersOnly) {
    EXPECT_EQ(Store::memory_cost("", ""), sizeof(HashTable::Entry));
    EXPECT_EQ(Store::memory_cost("k", std::string(15, 'v')), sizeof(HashTable::Entry));
    EXPECT_EQ(Store::memory_cost("k", std::string(16, 'v')), sizeof(HashTable::Entry) + 17);
    EXPECT_EQ(Store::memory_cost(std::string(100, 'k'), std::string(1000, 'v')),
              sizeof(HashTable::Entry) + 101 + 1001);
}

TEST_F(EvictionTest, EvictsInInsertionOrderWithoutOtherAccess) {
    for (int i = 0; i < 13; ++i) {
        ASSERT_TRUE(store_.set(std::to_string(i), "v"));
    }
    EXPECT_EQ(replica_.evicted, (Keys{"0", "1", "2"}));
    EXPECT_EQ(store_.size(), 10u);
    check_consistency();
}

TEST_F(EvictionTest, ReadsWritesAndExpireCountAsUseButTtlDoesNot) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    store_.get("0");
    replica_.use("0");
    store_.set("1", "w");
    store_.expire("2", 100000);
    store_.ttl_ms("3");
    store_.get("missing");
    for (int i = 10; i < 20; ++i) {
        store_.set(std::to_string(i), "v");
    }
    EXPECT_EQ(replica_.evicted, (Keys{"3", "4", "5", "6", "7", "8", "9", "0", "1", "2"}));
}

TEST_F(EvictionTest, OneLargeWriteEvictsOnlyAsManyAsNeeded) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    // Costs one entry plus two entries' worth of buffer.
    ASSERT_TRUE(store_.set("big", std::string(2 * kSmall - 1, 'x')));
    EXPECT_EQ(replica_.evicted, (Keys{"0", "1", "2"}));
    EXPECT_EQ(store_.stats().dataset_bytes, 10 * kSmall);
    check_consistency();
}

TEST_F(EvictionTest, OverwritesAreAccountedForInBothDirections) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    // Growing the oldest key must evict others, never the key itself.
    replica_.being_written = "0";
    ASSERT_TRUE(store_.set("0", std::string(3 * kSmall - 1, 'x')));
    EXPECT_EQ(replica_.evicted, (Keys{"1", "2", "3"}));
    check_consistency();
    ASSERT_TRUE(store_.set("0", "small"));
    EXPECT_EQ(store_.stats().dataset_bytes, 7 * kSmall);
    check_consistency();
    // Growing a key to the entire limit leaves only that key.
    ASSERT_TRUE(store_.set("0", std::string(9 * kSmall - 1, 'x')));
    EXPECT_EQ(store_.size(), 1u);
    EXPECT_EQ(store_.stats().dataset_bytes, 10 * kSmall);
    check_consistency();
}

TEST_F(EvictionTest, OversizedWriteIsRejectedWithoutSideEffects) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    store_.expire("0", 500);
    const std::string too_big(9 * kSmall, 'x');  // One byte more than fits.
    EXPECT_FALSE(store_.set("new", too_big));
    EXPECT_FALSE(store_.set("0", too_big));
    EXPECT_EQ(store_.stats().rejected_writes, 2u);
    EXPECT_TRUE(replica_.evicted.empty());
    EXPECT_EQ(store_.size(), 10u);
    EXPECT_EQ(*store_.get("0"), "v");
    EXPECT_EQ(store_.ttl_ms("0"), 500);
    check_consistency();
}

TEST_F(EvictionTest, ExpiredKeysAreReclaimedBeforeValidOnesAreEvicted) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v", i >= 7 ? 50 : 5000);
    }
    g_now += 50;  // The three newest keys are now dead, the oldest still valid.
    for (int i = 10; i < 13; ++i) {
        store_.set(std::to_string(i), "v");
    }
    EXPECT_TRUE(replica_.evicted.empty());
    EXPECT_EQ(store_.stats().expired, 3u);
    store_.set("13", "v");
    EXPECT_EQ(replica_.evicted, Keys{"0"});
    check_consistency();
}

TEST_F(EvictionTest, EvictedKeyLeavesNoDeadlineBehind) {
    store_.set("doomed", "v", 100);
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    EXPECT_EQ(replica_.evicted, Keys{"doomed"});
    EXPECT_EQ(store_.ms_until_next_expiration(), std::nullopt);
    store_.set("doomed", "again");
    g_now += 1000;
    EXPECT_EQ(store_.remove_expired(10), 0u);
    EXPECT_NE(store_.get("doomed"), nullptr);
}

TEST_F(EvictionTest, DeletingEverythingReturnsAccountingToZero) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), std::string(static_cast<std::size_t>(i) * 5, 'x'), 100 + i);
    }
    for (int i = 0; i < 10; ++i) {
        store_.erase(std::to_string(i));
    }
    EXPECT_EQ(store_.stats().dataset_bytes, 0u);
    EXPECT_EQ(store_.stats().expiring_keys, 0u);
}

TEST_F(EvictionTest, FailureToReportAnEvictionStopsTheWrite) {
    for (int i = 0; i < 10; ++i) {
        store_.set(std::to_string(i), "v");
    }
    replica_.calls_until_failure = 1;  // One eviction succeeds, the next fails.
    EXPECT_THROW(store_.set("big", std::string(3 * kSmall, 'x')), std::runtime_error);
    EXPECT_EQ(replica_.evicted, Keys{"0"});
    EXPECT_EQ(store_.get("big"), nullptr);
    EXPECT_EQ(store_.size(), 9u);
    check_consistency();
}

TEST(Eviction, WorksDuringIncrementalRehashing) {
    g_now = 1000;
    // Room for just over 4096 entries, so the limit is reached right after the
    // table starts growing from 4096 buckets and while it is still moving entries.
    Store store(4100 * kSmall, fake_clock);
    Replica replica;
    store.set_listener(&replica);
    std::size_t index_before = 0;
    int evicted_while_rehashing = 0;
    for (int i = 0; i < 6000; ++i) {
        index_before = store.stats().index_bytes;
        ASSERT_TRUE(store.set(std::to_string(i), "v"));
        // 4096 old plus 8192 new buckets exist only during the rehash.
        if (index_before == (4096 + 8192) * sizeof(void*) && i >= 4100) {
            ++evicted_while_rehashing;
            ASSERT_EQ(store.stats().dataset_bytes, replica.cost());
        }
    }
    EXPECT_GT(evicted_while_rehashing, 100);
    EXPECT_EQ(store.size(), 4100u);
    EXPECT_EQ(store.stats().index_bytes, 8192 * sizeof(void*));
    for (int i = 0; i < 6000; ++i) {
        ASSERT_EQ(store.get(std::to_string(i)) != nullptr, i >= 1900);
    }
}

TEST_F(EvictionTest, RestoringIgnoresTheLimitUntilItIsEnforced) {
    store_.set_listener(nullptr);
    for (int i = 0; i < 15; ++i) {
        store_.restore_set(std::to_string(i), "v",
                           i == 14 ? std::optional<std::int64_t>(g_now - 1) : std::nullopt);
        replica_.items.emplace(std::to_string(i),
                               Replica::Item{"v", i == 14 ? g_now - 1 : Store::kNoExpiration, 0});
    }
    store_.restore_set("0", "v", std::nullopt);
    replica_.use("0");
    EXPECT_EQ(store_.size(), 15u);
    store_.set_listener(&replica_);
    store_.enforce_limit();
    EXPECT_EQ(store_.stats().expired, 1u);
    EXPECT_EQ(replica_.evicted, (Keys{"1", "2", "3", "4"}));
    check_consistency();
}

TEST(Eviction, UnlimitedStoreNeverEvicts) {
    Store store;
    for (int i = 0; i < 10000; ++i) {
        ASSERT_TRUE(store.set(std::to_string(i), std::string(100, 'x')));
    }
    EXPECT_EQ(store.size(), 10000u);
    EXPECT_EQ(store.stats().evicted, 0u);
}

// The replica checks every eviction against exact LRU order and expiration rules.
TEST(Eviction, MatchesModelUnderRandomOperations) {
    g_now = 1000;
    std::mt19937 rng(77);
    Store store(300 * kSmall, fake_clock);
    Replica replica;
    store.set_listener(&replica);

    for (int step = 0; step < 60000; ++step) {
        const std::string key = std::to_string(rng() % 600);
        switch (rng() % 8) {
            case 0:
            case 1:
            case 2:
            case 3: {
                // Mostly small, sometimes large, occasionally impossible.
                const unsigned kind = rng() % 100;
                const std::size_t size = kind < 80   ? rng() % 60
                                         : kind < 98 ? rng() % (20 * kSmall)
                                                     : 300 * kSmall;
                const std::int64_t ttl = rng() % 3 == 0
                                             ? static_cast<std::int64_t>(1 + rng() % 2000)
                                             : Store::kNoExpiration;
                replica.being_written = key;
                ASSERT_EQ(store.set(key, std::string(size, 'x'), ttl), kind < 98);
                replica.being_written.clear();
                break;
            }
            case 4:
                if (store.get(key) != nullptr) {
                    replica.use(key);
                }
                break;
            case 5:
                store.expire(key, static_cast<std::int64_t>(rng() % 2000));
                break;
            case 6:
                store.erase(key);
                break;
            default:
                store.remove_expired(rng() % 5);
                g_now += static_cast<std::int64_t>(rng() % 20);
        }
        ASSERT_FALSE(HasFatalFailure()) << "step " << step;
        const StoreStats stats = store.stats();
        ASSERT_LE(stats.dataset_bytes, stats.max_memory);
        ASSERT_EQ(stats.keys, replica.items.size());
        if (step % 50 == 0) {
            ASSERT_EQ(stats.dataset_bytes, replica.cost());
        }
    }
    EXPECT_GT(store.stats().evicted, 1000u);
    EXPECT_GT(store.stats().expired, 1000u);
    EXPECT_GT(store.stats().rejected_writes, 100u);

    // Replaying the reports has reproduced the store exactly.
    const auto items = replica.items;
    for (const auto& [key, item] : items) {
        const std::string* value = store.get(key);
        ASSERT_EQ(value != nullptr, !Replica::is_expired(item));
        if (value != nullptr) {
            ASSERT_EQ(*value, item.value);
            ASSERT_EQ(store.ttl_ms(key), item.deadline == Store::kNoExpiration
                                             ? Store::kNoExpiration
                                             : item.deadline - g_now);
        }
    }
}

}  // namespace
}  // namespace quicksilver
