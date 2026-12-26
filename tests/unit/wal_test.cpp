#include "quicksilver/persistence/wal.h"

#include <gtest/gtest.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <system_error>
#include <vector>

#include "quicksilver/commands/dispatcher.h"

namespace {

// Fault injection. The definitions below replace the C library's for this whole
// program, so the real Wal code runs into the simulated failures.
struct Faults {
    std::size_t max_write = SIZE_MAX;      // Longest single write.
    std::size_t disk_space = SIZE_MAX;     // Bytes until writes fail with ENOSPC.
    bool sync_fails = false;
    int syncs = 0;
} g_faults;

}  // namespace

extern "C" ssize_t pwrite(int fd, const void* data, size_t size, off_t offset) {
    size = std::min({size, g_faults.max_write, g_faults.disk_space});
    if (size == 0) {
        errno = ENOSPC;
        return -1;
    }
    if (g_faults.disk_space != SIZE_MAX) {
        g_faults.disk_space -= size;
    }
    return ::syscall(SYS_pwrite64, fd, data, size, offset);
}

extern "C" int fdatasync(int fd) {
    ++g_faults.syncs;
    if (g_faults.sync_fails) {
        errno = EIO;
        return -1;
    }
    return static_cast<int>(::syscall(SYS_fdatasync, fd));
}

namespace quicksilver {
namespace {

std::int64_t g_mono = 0;
std::int64_t g_wall = 0;

using Contents = std::map<std::string, std::string>;

class WalTest : public testing::Test {
protected:
    void SetUp() override {
        g_faults = Faults();
        g_mono = 5000;
        g_wall = 1700000000000;
        char name[] = "/tmp/quicksilver-wal-XXXXXX";
        ASSERT_NE(::mkdtemp(name), nullptr);
        directory_ = name;
        options_.path = directory_ + "/wal";
        options_.wall_clock = [] { return g_wall; };
        options_.monotonic_clock = [] { return g_mono; };
        start();
    }
    void TearDown() override {
        stop();
        std::filesystem::remove_all(directory_);
    }

    void start(std::size_t max_memory = 0) {
        store_ = std::make_unique<Store>(max_memory, options_.monotonic_clock);
        wal_ = std::make_unique<Wal>(options_, *store_);
        store_->set_listener(wal_.get());
        store_->enforce_limit();
        wal_->commit();
    }
    // Like a crash: nothing is flushed that has not been committed.
    void stop() {
        store_.reset();
        wal_.reset();
    }
    void restart(std::size_t max_memory = 0) {
        stop();
        start(max_memory);
    }
    // As after a reboot, with `downtime` having passed on the wall clock.
    void reboot(std::int64_t downtime) {
        stop();
        g_mono = 7;
        g_wall += downtime;
        start();
    }

    void run(Request request) {
        ByteBuffer out;
        Dispatcher(*store_).execute(request, out);
        ASSERT_NE(out.view().front(), '-') << out.view();
        wal_->commit();
    }

    Contents contents() {
        Contents result;
        for (const char* key : {"a", "b", "c", "d", "e", "big"}) {
            if (const std::string* value = store_->get(key)) {
                result[key] = *value;
            }
        }
        return result;
    }

    std::string read_file() const {
        std::ifstream in(options_.path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    void write_file(const std::string& bytes) const {
        std::ofstream(options_.path, std::ios::binary | std::ios::trunc) << bytes;
    }

    // Runs a varied workload and returns, for the file size after each operation,
    // the contents at that point.
    std::map<std::size_t, Contents> workload() {
        std::map<std::size_t, Contents> states;
        const auto snapshot = [&] { states[wal_->file_size()] = contents(); };
        snapshot();
        for (const Request& request : std::vector<Request>{
                 {"SET", "a", "1"},
                 {"SET", "b", std::string("\0\r\n", 3), "PX", "100000"},
                 {"SET", "c", "3"},
                 {"SET", "a", "one"},
                 {"EXPIRE", "c", "100"},
                 {"DEL", "a", "b", "missing", "c"},  // One operation, three changes.
                 {"SET", "d", ""},
                 {"GET", "d"},
                 {"SET", "e", std::string(300, 'e')}}) {
            run(request);
            snapshot();
        }
        return states;
    }

    std::string directory_;
    WalOptions options_;
    std::unique_ptr<Store> store_;
    std::unique_ptr<Wal> wal_;
};

TEST_F(WalTest, RestoresEveryKindOfChange) {
    run({"SET", "a", "old"});
    run({"SET", "a", std::string("\0new", 4)});
    run({"SET", "b", "v", "EX", "100"});
    run({"SET", "c", "v"});
    run({"EXPIRE", "c", "50"});
    run({"SET", "d", "v"});
    run({"DEL", "d"});
    run({"SET", "e", "v", "EX", "5"});
    run({"SET", "e", "persistent"});
    restart();
    EXPECT_EQ(contents(), (Contents{{"a", std::string("\0new", 4)}, {"b", "v"}, {"c", "v"},
                                    {"e", "persistent"}}));
    EXPECT_EQ(store_->ttl_ms("b"), 100000);
    EXPECT_EQ(store_->ttl_ms("c"), 50000);
    EXPECT_EQ(store_->ttl_ms("e"), Store::kNoExpiration);
    EXPECT_EQ(wal_->recovery().operations, 9u);
}

TEST_F(WalTest, ContinuesTheSameLogAcrossRestarts) {
    for (int i = 0; i < 5; ++i) {
        run({"SET", "a", std::to_string(i)});
        run({"SET", std::string(1, static_cast<char>('b' + i % 3)), "v"});
        restart();
        EXPECT_EQ(*store_->get("a"), std::to_string(i));
        EXPECT_EQ(wal_->recovery().operations, static_cast<std::uint64_t>(2 * (i + 1)));
    }
}

TEST_F(WalTest, UncommittedChangesAreNotRecovered) {
    run({"SET", "a", "1"});
    store_->set("b", "2");
    store_->finish_operation();
    restart();
    EXPECT_EQ(contents(), (Contents{{"a", "1"}}));
}

TEST_F(WalTest, ReadsAddNothingToTheLog) {
    run({"SET", "a", "1"});
    const std::uint64_t size = wal_->file_size();
    g_faults.syncs = 0;
    run({"GET", "a"});
    run({"TTL", "a"});
    run({"DEL", "missing"});
    EXPECT_EQ(wal_->file_size(), size);
    EXPECT_EQ(g_faults.syncs, 0);
}

// Cuts the file at every byte. Whatever the position, recovery must yield exactly
// the operations that are complete.
TEST_F(WalTest, IncompleteFinalRecordIsDroppedAtEveryCut) {
    const auto states = workload();
    const std::string file = read_file();
    ASSERT_EQ(file.size(), states.rbegin()->first);
    for (std::size_t cut = 0; cut <= file.size(); ++cut) {
        stop();
        write_file(file.substr(0, cut));
        start();
        const auto last_complete = std::prev(states.upper_bound(std::max(cut, states.begin()->first)));
        ASSERT_EQ(contents(), last_complete->second) << "cut at " << cut;
        ASSERT_EQ(wal_->recovery().incomplete_bytes,
                  cut < wal::kFileHeaderSize ? 0 : cut - last_complete->first);
        // The log must be usable afterwards.
        run({"SET", "big", "after"});
        restart();
        ASSERT_EQ(*store_->get("big"), "after") << "cut at " << cut;
    }
}

TEST_F(WalTest, EveryDamagedByteIsDetected) {
    workload();
    const std::string file = read_file();
    stop();
    for (std::size_t i = 0; i < file.size(); ++i) {
        std::string damaged = file;
        damaged[i] = static_cast<char>(damaged[i] ^ 0x10);
        write_file(damaged);
        EXPECT_THROW(start(), WalCorruption) << "byte " << i;
        ASSERT_EQ(read_file(), damaged) << "a rejected file must not be modified";
    }
    write_file(file);
    start();
}

TEST_F(WalTest, MissingRecordIsDetected) {
    run({"SET", "a", "1"});
    const std::size_t begin = wal_->file_size();
    run({"SET", "b", "2"});
    const std::size_t end = wal_->file_size();
    run({"SET", "c", "3"});
    stop();
    write_file(read_file().erase(begin, end - begin));
    EXPECT_THROW(start(), WalCorruption);
    options_.repair = true;
    start();
}

TEST_F(WalTest, RepairKeepsThePrefixAndSavesTheRest) {
    run({"SET", "a", "1"});
    const std::size_t good = wal_->file_size();
    run({"SET", "b", "2"});
    run({"SET", "c", "3"});
    stop();
    std::string file = read_file();
    file[good + wal::kRecordHeaderSize + 3] ^= 1;
    write_file(file);
    options_.repair = true;
    start();
    EXPECT_EQ(contents(), (Contents{{"a", "1"}}));
    const RecoveryReport& report = wal_->recovery();
    EXPECT_EQ(report.corrupt_bytes, file.size() - good);
    EXPECT_NE(report.corruption.find("byte " + std::to_string(good)), std::string::npos);
    std::ifstream saved(report.discarded_path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(saved), {}), file.substr(good));
    options_.repair = false;
    run({"SET", "d", "4"});
    restart();
    EXPECT_EQ(contents(), (Contents{{"a", "1"}, {"d", "4"}}));
}

TEST_F(WalTest, InconsistentRecordIsNeverRepaired) {
    stop();
    std::string payload;
    wal::encode_change(payload, {wal::Change::Type::kSet, "a", "1", std::nullopt});
    wal::encode_change(payload, {wal::Change::Type::kErase, "missing", {}, std::nullopt});
    std::string header(wal::kRecordHeaderSize, '\0');
    wal::encode_record_header(header.data(), payload, 1);
    const std::string file = wal::encode_file_header() + header + payload;
    write_file(file);
    for (const bool repair : {false, true}) {
        options_.repair = repair;
        EXPECT_THROW(start(), std::runtime_error);
        EXPECT_EQ(read_file(), file);
    }
}

TEST_F(WalTest, ZeroFilledTailIsIncompleteButGarbageIsCorrupt) {
    run({"SET", "a", "1"});
    stop();
    const std::string file = read_file();
    write_file(file + std::string(5000, '\0'));
    start();
    EXPECT_EQ(wal_->recovery().incomplete_bytes, 5000u);
    EXPECT_EQ(contents(), (Contents{{"a", "1"}}));
    stop();
    write_file(file + std::string(5000, 'x'));
    EXPECT_THROW(start(), WalCorruption);
    write_file(file);
    start();
}

TEST_F(WalTest, RefusesForeignFilesAndVersions) {
    stop();
    for (const std::string& bytes :
         {std::string("hello"), std::string(100, 'x'), wal::encode_file_header(2)}) {
        write_file(bytes);
        EXPECT_THROW(start(), WalCorruption);
        EXPECT_EQ(read_file(), bytes);
    }
    std::filesystem::remove(options_.path);
    start();
}

TEST_F(WalTest, RefusesALogThatIsInUse) {
    Store other;
    EXPECT_THROW(Wal(options_, other), std::runtime_error);
}

TEST_F(WalTest, ShortWritesAreContinued) {
    g_faults.max_write = 7;
    const Contents expected = workload().rbegin()->second;
    g_faults.max_write = SIZE_MAX;
    restart();
    EXPECT_EQ(contents(), expected);
}

TEST_F(WalTest, FullDiskFailsTheCommitAndLeavesNoPartialRecord) {
    run({"SET", "a", "1"});
    const std::string before = read_file();
    g_faults.disk_space = 30;  // The record starts to be written, but does not fit.
    store_->set("b", std::string(100, 'x'));
    store_->finish_operation();
    EXPECT_THROW(wal_->commit(), std::system_error);
    EXPECT_EQ(read_file(), before);
    g_faults = Faults();
    EXPECT_THROW(wal_->commit(), std::logic_error) << "a failure must be final";
    restart();
    EXPECT_EQ(contents(), (Contents{{"a", "1"}}));
}

TEST_F(WalTest, FailedSyncIsReportedAndNeverRetried) {
    g_faults.sync_fails = true;
    store_->set("a", "1");
    store_->finish_operation();
    EXPECT_THROW(wal_->commit(), std::system_error);
    g_faults.sync_fails = false;
    g_faults.syncs = 0;
    EXPECT_THROW(wal_->commit(), std::logic_error);
    EXPECT_THROW(wal_->commit_and_sync(), std::logic_error);
    EXPECT_EQ(g_faults.syncs, 0);
}

TEST_F(WalTest, SyncPolicies) {
    const auto syncs_during = [this](const std::function<void()>& work) {
        g_faults.syncs = 0;
        work();
        return g_faults.syncs;
    };
    const auto write = [this] { run({"SET", "a", "1"}); };
    EXPECT_EQ(syncs_during(write), 1);
    EXPECT_EQ(syncs_during([this] { wal_->commit(); }), 0) << "nothing new to sync";
    EXPECT_EQ(wal_->ms_until_sync(), std::nullopt);

    options_.sync = SyncPolicy::kNever;
    restart();
    EXPECT_EQ(syncs_during(write), 0);
    EXPECT_EQ(wal_->ms_until_sync(), std::nullopt);
    EXPECT_EQ(syncs_during([this] { wal_->commit_and_sync(); }), 1);

    options_.sync = SyncPolicy::kEverySecond;
    restart();
    EXPECT_EQ(wal_->ms_until_sync(), std::nullopt);
    g_mono += 400;
    EXPECT_EQ(syncs_during(write), 0);
    EXPECT_EQ(wal_->ms_until_sync(), 600);
    g_mono += 599;
    EXPECT_EQ(syncs_during(write), 0);
    g_mono += 1;
    EXPECT_EQ(wal_->ms_until_sync(), 0);
    EXPECT_EQ(syncs_during([this] { wal_->commit(); }), 1);
    EXPECT_EQ(wal_->ms_until_sync(), std::nullopt);
}

TEST_F(WalTest, RecoveredStateIsSyncedBeforeUse) {
    options_.sync = SyncPolicy::kNever;
    restart();
    run({"SET", "a", "1"});
    g_faults.syncs = 0;
    restart();
    EXPECT_GE(g_faults.syncs, 1);
}

TEST_F(WalTest, DeadlinesAreAbsoluteAcrossReboots) {
    run({"SET", "a", "v", "PX", "10000"});
    run({"SET", "b", "v", "PX", "50000"});
    run({"SET", "c", "v"});
    reboot(20000);
    EXPECT_EQ(contents(), (Contents{{"b", "v"}, {"c", "v"}}));
    EXPECT_EQ(store_->ttl_ms("b"), 30000) << "downtime counts";
}

TEST_F(WalTest, ExtendedDeadlineSurvivesThoughTheFirstHasPassed) {
    run({"SET", "a", "v", "PX", "1000"});
    g_mono += 500;
    g_wall += 500;
    run({"EXPIRE", "a", "100"});
    reboot(50000);
    EXPECT_EQ(contents(), (Contents{{"a", "v"}}));
}

TEST_F(WalTest, KeySeenAsExpiredStaysGoneIfTheWallClockIsSetBack) {
    run({"SET", "a", "v", "PX", "1000"});
    g_mono += 1000;
    g_wall += 1000;
    run({"GET", "a"});  // Reclaims the key, which is logged.
    reboot(-500000);
    EXPECT_EQ(contents(), Contents{});
}

TEST_F(WalTest, EvictionsAreReplayedNotRecomputed) {
    const std::size_t small = Store::memory_cost("k", "v");
    restart(3 * small);
    run({"SET", "a", "v"});
    run({"SET", "b", "v"});
    run({"SET", "c", "v"});
    run({"GET", "a"});       // Not logged, yet it decides what is evicted next.
    run({"SET", "d", "v"});  // Evicts b. By write order alone it would be a.
    const Contents expected = {{"a", "v"}, {"c", "v"}, {"d", "v"}};
    EXPECT_EQ(contents(), expected);
    restart(3 * small);
    EXPECT_EQ(contents(), expected);
    restart();  // Without a limit, nothing evicted may return.
    EXPECT_EQ(contents(), expected);
}

TEST_F(WalTest, EvictionsAndTheirWriteAreOneRecord) {
    const std::size_t small = Store::memory_cost("k", "v");
    restart(3 * small);
    run({"SET", "a", "v"});
    run({"SET", "b", "v"});
    run({"SET", "c", "v"});
    const std::size_t before = wal_->file_size();
    run({"SET", "big", std::string(2 * small - 1, 'x')});
    EXPECT_EQ(store_->size(), 1u);
    const std::string file = read_file();
    for (std::size_t cut = before; cut < file.size(); ++cut) {
        stop();
        write_file(file.substr(0, cut));
        start(3 * small);
        ASSERT_EQ(store_->size(), 3u) << "evictions without the write, cut at " << cut;
    }
}

TEST_F(WalTest, LoweredLimitEvictsOnceAndLogsIt) {
    const std::size_t small = Store::memory_cost("k", "v");
    for (const char* key : {"a", "b", "c", "d"}) {
        run({"SET", key, "v"});
    }
    restart(2 * small);
    const Contents expected = {{"c", "v"}, {"d", "v"}};
    EXPECT_EQ(contents(), expected);
    restart();
    EXPECT_EQ(contents(), expected);
}

TEST_F(WalTest, LargeBatchesAreWrittenBeforeTheCommit) {
    for (int i = 0; i < 5; ++i) {
        store_->set("big", std::string(700000, static_cast<char>('0' + i)));
        store_->finish_operation();
    }
    EXPECT_GT(wal_->file_size(), 2000000u);
    wal_->commit();
    restart();
    EXPECT_EQ(*store_->get("big"), std::string(700000, '4'));
}

}  // namespace
}  // namespace quicksilver
