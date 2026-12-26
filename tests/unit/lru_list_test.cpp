#include "quicksilver/storage/lru_list.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <random>
#include <string>
#include <vector>

namespace quicksilver {
namespace {

class LruListTest : public testing::Test {
protected:
    HashTable::Entry& entry(int i) {
        const std::string key = std::to_string(i);
        HashTable::Entry* found = table_.find(key);
        return found != nullptr ? *found : *table_.insert_or_assign(key, "").first;
    }

    // Keys from oldest to newest, checking the links in both directions.
    std::vector<int> order() {
        std::vector<int> result;
        const HashTable::Entry* previous = nullptr;
        for (const auto* e = lru_.oldest(); e != nullptr; e = e->newer) {
            EXPECT_EQ(e->older, previous);
            result.push_back(std::stoi(e->key));
            previous = e;
        }
        return result;
    }

    HashTable table_;
    LruList lru_;
};

TEST_F(LruListTest, OrdersByMostRecentUse) {
    EXPECT_EQ(lru_.oldest(), nullptr);
    for (int i = 0; i < 4; ++i) {
        lru_.add(entry(i));
    }
    EXPECT_EQ(order(), (std::vector<int>{0, 1, 2, 3}));
    lru_.touch(entry(0));  // Oldest.
    EXPECT_EQ(order(), (std::vector<int>{1, 2, 3, 0}));
    lru_.touch(entry(2));  // Middle.
    EXPECT_EQ(order(), (std::vector<int>{1, 3, 0, 2}));
    lru_.touch(entry(2));  // Already newest.
    EXPECT_EQ(order(), (std::vector<int>{1, 3, 0, 2}));
}

TEST_F(LruListTest, RemovesFromEveryPosition) {
    for (int i = 0; i < 4; ++i) {
        lru_.add(entry(i));
    }
    lru_.remove(entry(1));
    EXPECT_EQ(order(), (std::vector<int>{0, 2, 3}));
    lru_.remove(entry(0));
    EXPECT_EQ(order(), (std::vector<int>{2, 3}));
    lru_.remove(entry(3));
    EXPECT_EQ(order(), (std::vector<int>{2}));
    lru_.remove(entry(2));
    EXPECT_EQ(lru_.oldest(), nullptr);
    lru_.add(entry(1));  // Usable again after becoming empty.
    EXPECT_EQ(order(), (std::vector<int>{1}));
}

TEST_F(LruListTest, MatchesModelUnderRandomOperations) {
    std::mt19937 rng(11);
    std::list<int> model;  // Oldest first.
    for (int step = 0; step < 20000; ++step) {
        const int id = static_cast<int>(rng() % 50);
        const auto it = std::find(model.begin(), model.end(), id);
        if (it == model.end()) {
            lru_.add(entry(id));
            model.push_back(id);
        } else if (rng() % 3 == 0) {
            lru_.remove(entry(id));
            model.erase(it);
        } else {
            lru_.touch(entry(id));
            model.splice(model.end(), model, it);
        }
        ASSERT_EQ(order(), std::vector<int>(model.begin(), model.end()));
    }
}

}  // namespace
}  // namespace quicksilver
