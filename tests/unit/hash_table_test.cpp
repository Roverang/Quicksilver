#include "quicksilver/storage/hash_table.h"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <unordered_map>
#include <utility>

namespace quicksilver {
namespace {

using namespace std::string_literals;

std::uint64_t constant_hash(std::string_view, const HashSeed&) { return 42; }

// Keys share full hashes in large groups, mixing long chains with resizing.
std::uint64_t weak_hash(std::string_view key, const HashSeed& seed) {
    return siphash24(key, seed) % 32;
}

std::string key(int i) { return "key:" + std::to_string(i); }
std::string value(int i) { return "a value long enough to live on the heap " + std::to_string(i); }

// Returns whether the key was inserted rather than updated.
bool put(HashTable& table, std::string k, std::string v) {
    return table.insert_or_assign(std::move(k), std::move(v)).second;
}

void expect_value(HashTable& table, const std::string& k, const std::string& expected) {
    const HashTable::Entry* found = table.find(k);
    ASSERT_NE(found, nullptr) << k;
    EXPECT_EQ(found->value, expected);
}

// Inserts key(0..n-1), stopping right after a rehash from `old_buckets` starts.
int fill_until_growing_from(HashTable& table, std::size_t old_buckets) {
    int n = 0;
    while (!(table.rehashing() && table.bucket_count() == old_buckets * 2)) {
        put(table, key(n), value(n));
        ++n;
    }
    return n;
}

void finish_rehash(HashTable& table) {
    while (table.rehashing()) {
        table.find("no such key");
    }
}

TEST(HashTable, InsertFindUpdateErase) {
    HashTable table;
    EXPECT_EQ(table.find("k"), nullptr);
    EXPECT_FALSE(table.erase("k"));
    EXPECT_TRUE(put(table, "k", "one"));
    expect_value(table, "k", "one");
    EXPECT_FALSE(put(table, "k", "two"));
    expect_value(table, "k", "two");
    EXPECT_EQ(table.size(), 1u);
    EXPECT_TRUE(table.erase("k"));
    EXPECT_FALSE(table.erase("k"));
    EXPECT_EQ(table.find("k"), nullptr);
    EXPECT_EQ(table.size(), 0u);
}

TEST(HashTable, OverwritingWithAShortValueFreesTheOldBuffer) {
    HashTable table;
    put(table, "k", std::string(1 << 20, 'x'));
    put(table, "k", "short");
    EXPECT_LT(table.find("k")->value.capacity(), 100u);
}

TEST(HashTable, UnusualKeysAndValues) {
    HashTable table;
    const std::string huge(1 << 20, 'h');
    put(table, "", "empty key");
    put(table, "\0"s, "nul");
    put(table, "\0\0"s, "");
    put(table, huge, huge);
    EXPECT_EQ(table.size(), 4u);
    expect_value(table, "", "empty key");
    expect_value(table, "\0"s, "nul");
    expect_value(table, "\0\0"s, "");
    expect_value(table, huge, huge);
    EXPECT_TRUE(table.erase(""));
    EXPECT_EQ(table.find(""), nullptr);
    EXPECT_EQ(table.size(), 3u);
}

TEST(HashTable, ErasesHeadMiddleAndTailOfOneChain) {
    for (int victim = 0; victim < 5; ++victim) {
        HashTable table(constant_hash);
        for (int i = 0; i < 5; ++i) {
            put(table, key(i), value(i));
        }
        EXPECT_TRUE(table.erase(key(victim)));
        for (int i = 0; i < 5; ++i) {
            if (i == victim) {
                EXPECT_EQ(table.find(key(i)), nullptr);
            } else {
                expect_value(table, key(i), value(i));
            }
        }
    }
}

TEST(HashTable, SurvivesEveryKeyColliding) {
    HashTable table(constant_hash);
    constexpr int kCount = 2000;
    for (int i = 0; i < kCount; ++i) {
        ASSERT_TRUE(put(table, key(i), value(i)));
    }
    for (int i = 0; i < kCount; ++i) {
        expect_value(table, key(i), value(i));
    }
    for (int i = 0; i < kCount; i += 2) {
        ASSERT_TRUE(table.erase(key(i)));
    }
    for (int i = 0; i < kCount; ++i) {
        ASSERT_EQ(table.find(key(i)) != nullptr, i % 2 == 1);
    }
}

TEST(HashTable, LookupsFindEveryKeyDuringRehash) {
    HashTable table;
    const int n = fill_until_growing_from(table, 4096);
    int checked_while_rehashing = 0;
    for (int i = 0; i < n; ++i) {
        checked_while_rehashing += table.rehashing() ? 1 : 0;
        expect_value(table, key(i), value(i));
    }
    EXPECT_GT(checked_while_rehashing, 500);
    EXPECT_FALSE(table.rehashing()) << "lookups alone must complete a rehash";
}

TEST(HashTable, UpdatesDuringRehashDoNotDuplicateKeys) {
    HashTable table;
    const int n = fill_until_growing_from(table, 4096);
    int updated = 0;
    for (; table.rehashing(); ++updated) {
        ASSERT_LT(updated, n);
        ASSERT_FALSE(put(table, key(updated), "new"));
    }
    EXPECT_GT(updated, 500);
    EXPECT_EQ(table.size(), static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        expect_value(table, key(i), i < updated ? "new" : value(i));
        ASSERT_TRUE(table.erase(key(i)));
        ASSERT_EQ(table.find(key(i)), nullptr) << "a stale copy resurfaced";
    }
    EXPECT_EQ(table.size(), 0u);
}

TEST(HashTable, ErasuresDuringRehashAreFinal) {
    HashTable table;
    const int n = fill_until_growing_from(table, 4096);
    int erased = 0;
    for (; table.rehashing(); ++erased) {
        ASSERT_TRUE(table.erase(key(erased)));
    }
    EXPECT_GT(erased, 500);
    for (int i = 0; i < n; ++i) {
        ASSERT_EQ(table.find(key(i)) != nullptr, i >= erased) << i;
    }
}

TEST(HashTable, KeyErasedAndReinsertedDuringRehash) {
    HashTable table;
    fill_until_growing_from(table, 4096);
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(table.erase(key(i)));
        ASSERT_TRUE(put(table, key(i), "again"));
    }
    ASSERT_TRUE(table.rehashing());
    finish_rehash(table);
    for (int i = 0; i < 100; ++i) {
        expect_value(table, key(i), "again");
    }
}

TEST(HashTable, RehashWorkIsBoundedEvenForOneLongChain) {
    HashTable table(constant_hash);
    fill_until_growing_from(table, 1024);
    // About 1025 entries sit in one bucket. Moving buckets whole would relocate
    // them all in one operation; at 8 units each it takes over 100.
    int operations = 0;
    for (; table.rehashing(); ++operations) {
        table.find("no such key");
    }
    EXPECT_GT(operations, 100);
    EXPECT_LE(operations, 1 + 2 * 1025 / 8);
}

TEST(HashTable, ErasesByEntryPointer) {
    for (const HashTable::HashFunction hash : {&siphash24, &constant_hash}) {
        HashTable table(hash);
        const int n = fill_until_growing_from(table, 512);
        for (int i = 0; i < n; i += 2) {  // Both during and after the rehash.
            table.erase(table.find(key(i)));
        }
        EXPECT_EQ(table.size(), static_cast<std::size_t>(n / 2));
        for (int i = 0; i < n; ++i) {
            ASSERT_EQ(table.find(key(i)) != nullptr, i % 2 == 1);
        }
    }
}

TEST(HashTable, EntryPointersSurviveRehashing) {
    HashTable table;
    put(table, "pinned", "v");
    const HashTable::Entry* pinned = table.find("pinned");
    for (int i = 0; i < 10000; ++i) {
        put(table, key(i), value(i));
    }
    EXPECT_EQ(table.find("pinned"), pinned);
}

TEST(HashTable, ShrinksIncrementallyAfterMassDeletion) {
    HashTable table;
    constexpr int kCount = 50000;
    for (int i = 0; i < kCount; ++i) {
        put(table, key(i), value(i));
    }
    const std::size_t peak = table.bucket_count();
    for (int i = 100; i < kCount; ++i) {
        ASSERT_TRUE(table.erase(key(i)));
    }
    EXPECT_LT(table.bucket_count(), peak);
    for (int i = 0; i < kCount; ++i) {  // Reads alone finish the shrinking.
        ASSERT_EQ(table.find(key(i)) != nullptr, i < 100);
    }
    EXPECT_LE(table.bucket_count(), 1024u);
    for (int i = 0; i < 100; ++i) {
        expect_value(table, key(i), value(i));
        ASSERT_TRUE(table.erase(key(i)));
    }
    for (int i = 0; i < 1000; ++i) {
        table.find("no such key");
    }
    EXPECT_EQ(table.bucket_count(), HashTable::kMinBuckets);
}

TEST(HashTable, DoesNotThrashAroundAResizeThreshold) {
    HashTable table;
    const int n = fill_until_growing_from(table, 1024);
    finish_rehash(table);
    const std::size_t buckets = table.bucket_count();
    for (int i = 0; i < 1000; ++i) {
        table.erase(key(n - 1));
        table.erase(key(n - 2));
        put(table, key(n - 2), "x");
        put(table, key(n - 1), "x");
        ASSERT_FALSE(table.rehashing());
    }
    EXPECT_EQ(table.bucket_count(), buckets);
}

TEST(HashTable, OneMillionKeysKeepLoadFactorBounded) {
    HashTable table;
    constexpr int kCount = 1000000;
    for (int i = 0; i < kCount; ++i) {
        ASSERT_TRUE(put(table, key(i), std::to_string(i)));
        // Holds only if every rehash finishes before the next growth is due.
        ASSERT_LE(table.size(), table.bucket_count() + 1);
    }
    for (int i = 0; i < kCount; ++i) {
        const HashTable::Entry* found = table.find(key(i));
        ASSERT_NE(found, nullptr);
        ASSERT_EQ(found->value, std::to_string(i));
    }
    EXPECT_EQ(table.find(key(kCount)), nullptr);
    EXPECT_EQ(table.size(), static_cast<std::size_t>(kCount));
}

class HashTableRandomized : public testing::TestWithParam<HashTable::HashFunction> {};

// Compares against std::unordered_map as a trusted model. The bias alternates
// between inserting and erasing so the table repeatedly grows and shrinks.
TEST_P(HashTableRandomized, MatchesModel) {
    std::mt19937 rng(2024);
    HashTable table(GetParam());
    std::unordered_map<std::string, std::string> model;
    int operations_while_rehashing = 0;
    for (int i = 0; i < 200000; ++i) {
        const std::string k = key(static_cast<int>(rng() % 3000));
        const bool growing = (i / 20000) % 2 == 0;
        operations_while_rehashing += table.rehashing() ? 1 : 0;
        const unsigned action = rng() % 10;
        if (action < 2) {
            const auto it = model.find(k);
            const HashTable::Entry* found = table.find(k);
            ASSERT_EQ(found != nullptr, it != model.end());
            if (found != nullptr) {
                ASSERT_EQ(found->value, it->second);
            }
        } else if ((action < 9) == growing) {
            ASSERT_EQ(put(table, k, value(i)),
                      model.insert_or_assign(k, value(i)).second);
        } else {
            ASSERT_EQ(table.erase(k), model.erase(k) == 1);
        }
        ASSERT_EQ(table.size(), model.size());
    }
    EXPECT_GT(operations_while_rehashing, 1000);
    for (const auto& [k, v] : model) {
        expect_value(table, k, v);
    }
}

INSTANTIATE_TEST_SUITE_P(Hashes, HashTableRandomized, testing::Values(siphash24, weak_hash),
                         [](const auto& test) { return test.index == 0 ? "SipHash" : "Weak"; });

// Leaks and double frees are reported by the sanitizer build.
TEST(HashTable, DestructionDuringRehashReleasesBothArrays) {
    HashTable table;
    fill_until_growing_from(table, 4096);
    for (int i = 0; i < 100; ++i) {
        table.find(key(i));
    }
    ASSERT_TRUE(table.rehashing());
}

}  // namespace
}  // namespace quicksilver
