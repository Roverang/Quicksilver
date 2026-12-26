#include "quicksilver/storage/expiration_heap.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace quicksilver {
namespace {

class ExpirationHeapTest : public testing::Test {
protected:
    HashTable::Entry& entry(int i) {
        const std::string key = std::to_string(i);
        HashTable::Entry* found = table_.find(key);
        return found != nullptr ? *found : *table_.insert_or_assign(key, "").first;
    }

    std::vector<std::int64_t> drain() {
        std::vector<std::int64_t> deadlines;
        while (!heap_.empty()) {
            deadlines.push_back(heap_.deadline(heap_.top()));
            heap_.remove(heap_.top());
        }
        return deadlines;
    }

    HashTable table_;
    ExpirationHeap heap_;
};

TEST_F(ExpirationHeapTest, YieldsDeadlinesInOrder) {
    const std::vector<std::int64_t> deadlines = {5, 3, 8, 3, -1, 9, 0, 7};
    for (std::size_t i = 0; i < deadlines.size(); ++i) {
        heap_.set(entry(static_cast<int>(i)), deadlines[i]);
    }
    EXPECT_EQ(drain(), (std::vector<std::int64_t>{-1, 0, 3, 3, 5, 7, 8, 9}));
}

TEST_F(ExpirationHeapTest, ChangingADeadlineReplacesTheOldOne) {
    for (int i = 0; i < 10; ++i) {
        heap_.set(entry(i), i);
    }
    heap_.set(entry(0), 100);  // Earliest becomes latest,
    heap_.set(entry(9), -5);   // and latest becomes earliest.
    EXPECT_EQ(heap_.size(), 10u);
    EXPECT_EQ(&heap_.top(), &entry(9));
    EXPECT_EQ(drain(), (std::vector<std::int64_t>{-5, 1, 2, 3, 4, 5, 6, 7, 8, 100}));
}

TEST_F(ExpirationHeapTest, RemovingAnAbsentEntryDoesNothing) {
    heap_.set(entry(1), 1);
    heap_.remove(entry(2));
    EXPECT_EQ(heap_.size(), 1u);
    heap_.remove(entry(1));
    heap_.remove(entry(1));
    EXPECT_TRUE(heap_.empty());
    EXPECT_FALSE(ExpirationHeap::contains(entry(1)));
}

TEST_F(ExpirationHeapTest, ReturnsMemoryAfterMassRemoval) {
    for (int i = 0; i < 10000; ++i) {
        heap_.set(entry(i), 10000 - i);
    }
    const std::size_t peak = heap_.capacity_bytes();
    EXPECT_GE(peak, 10000 * 16u);
    for (int i = 0; i < 9900; ++i) {
        heap_.remove(entry(i));
    }
    EXPECT_LT(heap_.capacity_bytes(), peak / 10);
    const std::vector<std::int64_t> left = drain();
    EXPECT_EQ(left.size(), 100u);
    EXPECT_TRUE(std::is_sorted(left.begin(), left.end()));
}

TEST_F(ExpirationHeapTest, MatchesModelUnderRandomOperations) {
    std::mt19937 rng(99);
    std::map<int, std::int64_t> model;
    for (int step = 0; step < 50000; ++step) {
        const int id = static_cast<int>(rng() % 200);
        if (rng() % 3 == 0) {
            heap_.remove(entry(id));
            model.erase(id);
        } else {
            const auto deadline = static_cast<std::int64_t>(rng() % 1000);
            heap_.set(entry(id), deadline);
            model[id] = deadline;
        }
        ASSERT_EQ(heap_.size(), model.size());
        ASSERT_EQ(ExpirationHeap::contains(entry(id)), model.count(id) == 1);
        if (!model.empty()) {
            const auto earliest =
                std::min_element(model.begin(), model.end(),
                                 [](const auto& a, const auto& b) { return a.second < b.second; });
            ASSERT_EQ(heap_.deadline(heap_.top()), earliest->second);
        }
    }
    for (const auto& [id, deadline] : model) {
        ASSERT_EQ(heap_.deadline(entry(id)), deadline);
    }
}

}  // namespace
}  // namespace quicksilver
