#include "quicksilver/storage/store.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <ctime>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace quicksilver {
namespace {

std::int64_t g_now = 0;

// Records mutations as text, and fails when told to.
class RecordingListener : public MutationListener {
public:
    void on_set(std::string_view key, std::string_view value, std::int64_t ttl_ms) override {
        record("set " + std::string(key) + " " + std::string(value) + " " +
               std::to_string(ttl_ms));
    }
    void on_expire(std::string_view key, std::int64_t ttl_ms) override {
        record("expire " + std::string(key) + " " + std::to_string(ttl_ms));
    }
    void on_erase(std::string_view key, EraseReason reason) override {
        const char* names[] = {"command", "expired", "evicted"};
        record("erase " + std::string(key) + " " + names[static_cast<int>(reason)]);
    }
    void on_operation_end() override { record("end"); }

    // Returns what was recorded since the last call.
    std::vector<std::string> take() { return std::exchange(log_, {}); }

    int failures = 0;  // How many of the next calls throw.

private:
    void record(std::string line) {
        if (failures > 0) {
            --failures;
            throw std::runtime_error("log failure");
        }
        log_.push_back(std::move(line));
    }

    std::vector<std::string> log_;
};

using Log = std::vector<std::string>;

class StoreTest : public testing::Test {
protected:
    void SetUp() override { g_now = 1000; }

    bool has(const std::string& key) { return store_.get(key) != nullptr; }

    RecordingListener listener_;
    Store store_{0, [] { return g_now; }};
};

TEST_F(StoreTest, KeyDisappearsExactlyAtItsDeadline) {
    store_.set("k", "v", 100);
    g_now += 99;
    ASSERT_TRUE(has("k"));
    EXPECT_EQ(store_.ttl_ms("k"), 1);
    g_now += 1;
    EXPECT_FALSE(has("k"));
    EXPECT_EQ(store_.size(), 0u) << "access must reclaim the key";
}

TEST_F(StoreTest, EveryOperationTreatsAnExpiredKeyAsAbsent) {
    const auto expired_key = [this] {
        store_.set("k", "old", 1);
        g_now += 1;
        return std::string("k");
    };
    EXPECT_EQ(store_.get(expired_key()), nullptr);
    EXPECT_EQ(store_.ttl_ms(expired_key()), Store::kNoKey);
    EXPECT_FALSE(store_.erase(expired_key()));
    EXPECT_FALSE(store_.expire(expired_key(), 100));
    EXPECT_FALSE(has("k")) << "EXPIRE must not revive a key";
    store_.set(expired_key(), "new");
    EXPECT_EQ(*store_.get("k"), "new");
    EXPECT_EQ(store_.ttl_ms("k"), Store::kNoExpiration);
}

TEST_F(StoreTest, TtlReportsMissingAndPersistentKeys) {
    EXPECT_EQ(store_.ttl_ms("k"), Store::kNoKey);
    store_.set("k", "v");
    EXPECT_EQ(store_.ttl_ms("k"), Store::kNoExpiration);
    EXPECT_TRUE(store_.expire("k", 500));
    EXPECT_EQ(store_.ttl_ms("k"), 500);
    EXPECT_FALSE(store_.expire("missing", 500));
}

TEST_F(StoreTest, NewDeadlineReplacesTheOldOne) {
    store_.set("later", "v", 100);
    store_.set("sooner", "v", 100);
    store_.expire("later", 1000);
    store_.expire("sooner", 10);
    g_now += 10;
    EXPECT_EQ(store_.remove_expired(10), 1u);
    EXPECT_FALSE(has("sooner"));
    g_now += 500;  // Well past the original deadline.
    EXPECT_EQ(store_.remove_expired(10), 0u);
    EXPECT_TRUE(has("later"));
}

TEST_F(StoreTest, PlainSetClearsTheDeadline) {
    store_.set("k", "old", 100);
    store_.set("k", "new");
    EXPECT_EQ(store_.ms_until_next_expiration(), std::nullopt);
    g_now += 1000;
    EXPECT_EQ(store_.remove_expired(10), 0u);
    EXPECT_EQ(*store_.get("k"), "new");
}

TEST_F(StoreTest, RecreatedKeyIsNotHitByThePreviousDeadline) {
    store_.set("k", "old", 100);
    EXPECT_TRUE(store_.erase("k"));
    store_.set("k", "new");
    g_now += 1000;
    EXPECT_EQ(store_.remove_expired(10), 0u);
    EXPECT_EQ(*store_.get("k"), "new");
}

TEST_F(StoreTest, ZeroAndNegativeTtlDeleteImmediately) {
    for (const std::int64_t ttl : {std::int64_t{0}, std::int64_t{-1}, INT64_MIN}) {
        store_.set("k", "v", 100);
        EXPECT_TRUE(store_.expire("k", ttl));
        EXPECT_FALSE(has("k"));
        EXPECT_EQ(store_.ms_until_next_expiration(), std::nullopt);
    }
}

TEST_F(StoreTest, LongestTtlDoesNotOverflow) {
    g_now = INT64_MAX / 4;
    store_.set("k", "v", Store::kMaxTtlMs);
    EXPECT_EQ(store_.ttl_ms("k"), Store::kMaxTtlMs);
}

TEST_F(StoreTest, ReportsTimeUntilNextExpiration) {
    EXPECT_EQ(store_.ms_until_next_expiration(), std::nullopt);
    store_.set("a", "v", 300);
    store_.set("b", "v", 200);
    EXPECT_EQ(store_.ms_until_next_expiration(), 200);
    store_.erase("b");
    EXPECT_EQ(store_.ms_until_next_expiration(), 300);
    g_now += 5000;
    EXPECT_EQ(store_.ms_until_next_expiration(), 0);
}

TEST_F(StoreTest, MassExpirationIsReclaimedInBoundedSteps) {
    constexpr int kCount = 100000;
    for (int i = 0; i < kCount; ++i) {
        store_.set(std::to_string(i), "v", 50);
    }
    store_.set("survivor", "v");
    g_now += 50;
    EXPECT_FALSE(has("77777")) << "not yet reclaimed, but must be invisible";
    int steps = 0;
    while (const std::size_t removed = store_.remove_expired(200)) {
        ASSERT_LE(removed, 200u);
        ++steps;
    }
    EXPECT_EQ(steps, kCount / 200);
    EXPECT_EQ(store_.size(), 1u);
    EXPECT_TRUE(has("survivor"));
}

// Expiration removes entries while the table is moving them between arrays. The
// model is a map from key to value and deadline, where 0 means no deadline.
TEST_F(StoreTest, MatchesModelWhileGrowingShrinkingAndExpiring) {
    std::mt19937 rng(4);
    std::map<std::string, std::pair<std::string, std::int64_t>> model;
    const auto model_find = [&](const std::string& key) {
        const auto it = model.find(key);
        return it != model.end() && it->second.second != 0 && it->second.second <= g_now
                   ? model.end()
                   : it;
    };
    for (int step = 0; step < 300000; ++step) {
        const std::string key = std::to_string(rng() % 5000);
        const std::string value = std::to_string(step);
        // Alternate between filling with long deadlines and letting keys die.
        const bool filling = (step / 30000) % 2 == 0;
        const auto ttl = static_cast<std::int64_t>(1 + rng() % (filling ? 100000 : 300));
        const auto it = model_find(key);
        const bool exists = it != model.end();
        switch (rng() % 8) {
            case 0:
                store_.set(key, value);
                model[key] = {value, 0};
                break;
            case 1:
            case 2:
                store_.set(key, value, ttl);
                model[key] = {value, g_now + ttl};
                break;
            case 3:
                ASSERT_EQ(store_.expire(key, ttl), exists);
                if (exists) {
                    it->second.second = g_now + ttl;
                }
                break;
            case 4:
                ASSERT_EQ(store_.erase(key), exists);
                model.erase(key);
                break;
            case 5: {
                const std::string* found = store_.get(key);
                ASSERT_EQ(found != nullptr, exists);
                if (exists) {
                    ASSERT_EQ(*found, it->second.first);
                }
                break;
            }
            case 6:
                ASSERT_EQ(store_.ttl_ms(key), !exists                  ? Store::kNoKey
                                              : it->second.second == 0 ? Store::kNoExpiration
                                                                       : it->second.second - g_now);
                break;
            default:
                store_.remove_expired(rng() % 50);
                g_now += static_cast<std::int64_t>(rng() % 4);
        }
    }
    while (store_.remove_expired(1000) > 0) {
    }
    std::size_t live = 0;
    for (const auto& item : model) {
        const bool exists = model_find(item.first) != model.end();
        live += exists ? 1 : 0;
        ASSERT_EQ(has(item.first), exists);
    }
    EXPECT_GT(live, 0u);
    EXPECT_EQ(store_.size(), live);
}

TEST_F(StoreTest, ReportsEveryChangeAndNothingElse) {
    store_.set_listener(&listener_);
    store_.set("a", "1");
    store_.set("b", "2", 50);
    store_.expire("a", 70);
    EXPECT_EQ(listener_.take(), (Log{"set a 1 -1", "set b 2 50", "expire a 70"}));

    store_.get("a");
    store_.ttl_ms("a");
    store_.erase("missing");
    store_.expire("missing", 10);
    store_.remove_expired(10);
    EXPECT_EQ(listener_.take(), Log{});

    g_now += 60;
    store_.get("b");  // Even a read can remove a key.
    EXPECT_EQ(listener_.take(), Log{"erase b expired"});
    g_now += 60;
    store_.remove_expired(10);
    EXPECT_EQ(listener_.take(), (Log{"erase a expired", "end"}));

    store_.set("c", "3");
    store_.erase("c");
    store_.set("d", "4");
    store_.expire("d", 0);
    EXPECT_EQ(listener_.take(), (Log{"set c 3 -1", "erase c command", "set d 4 -1",
                                     "erase d command"}));
}

TEST_F(StoreTest, ChangeIsNotAppliedIfReportingItFails) {
    store_.set("k", "old", 100);
    store_.set_listener(&listener_);
    const auto expect_failure = [this](auto operation) {
        listener_.failures = 1;
        EXPECT_THROW(operation(), std::runtime_error);
        EXPECT_EQ(*store_.get("k"), "old");
        EXPECT_EQ(store_.ttl_ms("k"), 100);
        EXPECT_EQ(store_.size(), 1u);
    };
    expect_failure([this] { store_.set("k", "new"); });
    expect_failure([this] { store_.set("other", "v"); });
    expect_failure([this] { store_.erase("k"); });
    expect_failure([this] { store_.expire("k", 5); });
}

TEST_F(StoreTest, BackgroundExpirationsAreSeparateOperations) {
    store_.set("a", "1", 10);
    store_.set("b", "2", 20);
    store_.set_listener(&listener_);
    g_now += 30;
    store_.remove_expired(10);
    EXPECT_EQ(listener_.take(), (Log{"erase a expired", "end", "erase b expired", "end"}));
}

TEST_F(StoreTest, RestoreAppliesChangesLiterally) {
    store_.set_listener(&listener_);
    store_.restore_set("extended", "v", g_now - 500);  // Already past,
    store_.restore_set("dead", "v", g_now - 500);
    store_.restore_set("plain", "old", g_now + 10);
    store_.restore_set("plain", "new", std::nullopt);
    EXPECT_EQ(store_.size(), 3u) << "nothing may be reclaimed while restoring";
    EXPECT_TRUE(store_.restore_expire("extended", g_now + 100));  // but extended later.
    EXPECT_FALSE(store_.restore_expire("missing", g_now));
    EXPECT_FALSE(store_.restore_erase("missing"));
    EXPECT_EQ(listener_.take(), Log{}) << "restoring must not be logged again";

    EXPECT_EQ(store_.ttl_ms("extended"), 100);
    EXPECT_EQ(store_.ttl_ms("plain"), Store::kNoExpiration);
    EXPECT_FALSE(has("dead"));
    EXPECT_EQ(listener_.take(), Log{"erase dead expired"});
    EXPECT_TRUE(store_.restore_erase("plain"));
    EXPECT_EQ(store_.stats().dataset_bytes, Store::memory_cost("extended", "v"));
}

TEST(Clock, AdvancesInMilliseconds) {
    const std::int64_t start = monotonic_ms();
    timespec pause{0, 20 * 1000 * 1000};
    nanosleep(&pause, nullptr);
    const std::int64_t elapsed = monotonic_ms() - start;
    EXPECT_GE(elapsed, 19);
    EXPECT_LT(elapsed, 5000);
}

}  // namespace
}  // namespace quicksilver
