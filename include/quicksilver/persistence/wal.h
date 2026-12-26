#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "quicksilver/clock.h"
#include "quicksilver/network/unique_fd.h"
#include "quicksilver/persistence/wal_format.h"
#include "quicksilver/storage/mutation_listener.h"
#include "quicksilver/storage/store.h"

namespace quicksilver {

// The log contains damage that an interrupted write cannot explain.
class WalCorruption : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class SyncPolicy {
    kAlways,       // commit() returns only once the data is on stable storage.
    kEverySecond,  // Data reaches stable storage within about a second.
    kNever,        // Left to the operating system.
};

struct WalOptions {
    std::string path;
    SyncPolicy sync = SyncPolicy::kAlways;
    // If the log is corrupted, keep the part before the damage and move the rest to
    // a separate file, instead of failing.
    bool repair = false;
    Store::Clock wall_clock = unix_ms;
    Store::Clock monotonic_clock = monotonic_ms;  // Must be the store's clock.
};

struct RecoveryReport {
    std::uint64_t operations = 0;
    std::uint64_t incomplete_bytes = 0;  // Dropped from an interrupted final write.
    std::uint64_t corrupt_bytes = 0;     // Moved to `discarded_path` by a repair.
    std::string discarded_path;
    std::string corruption;  // Description of what was repaired.
};

// Write-ahead log: records every change to a Store and restores it on startup.
//
// Changes are collected in memory and written by commit(). Nothing may be
// acknowledged to a client before the commit() that covers it has returned.
//
// Any I/O failure throws std::system_error and is final: the state of the file is
// then uncertain, so the object refuses all further work. The process should exit
// and recover from the file.
class Wal : public MutationListener {
public:
    // Opens or creates the log, locks it against other processes and replays it into
    // `store`, which must be empty and must not have this log as its listener yet.
    // Throws WalCorruption, std::system_error or std::runtime_error.
    Wal(WalOptions options, Store& store);

    const RecoveryReport& recovery() const { return report_; }

    void on_set(std::string_view key, std::string_view value, std::int64_t ttl_ms) override;
    void on_expire(std::string_view key, std::int64_t ttl_ms) override;
    void on_erase(std::string_view key, EraseReason reason) override;
    void on_operation_end() override;

    // Writes all finished operations and makes them as durable as the policy
    // demands. After it returns they survive a crash of this process; with kAlways,
    // also a crash of the machine.
    void commit();
    // Writes and syncs everything, whatever the policy. For a clean shutdown.
    void commit_and_sync();
    // When commit() must next be called to keep to the policy even without new
    // changes, or nullopt if it need not be.
    std::optional<std::int64_t> ms_until_sync() const;

    std::uint64_t file_size() const { return file_size_; }

private:
    void open_and_lock();
    void create_header();
    void replay(Store& store);
    void apply(Store& store, const wal::Change& change, std::int64_t clock_offset,
               std::uint64_t record_offset) const;
    void save_and_cut_tail(std::uint64_t offset);
    void truncate(std::uint64_t size);

    void add_change(const wal::Change& change);
    void write_pending();
    void sync();
    void check_usable() const;

    WalOptions options_;
    RecoveryReport report_;
    UniqueFd file_;
    std::uint64_t file_size_ = 0;  // End of the last completely written record.
    std::uint64_t next_sequence_ = 1;

    std::string pending_;  // Encoded records that have not been written yet.
    // Where the record of the current operation starts in pending_, if it has
    // changes.
    std::optional<std::size_t> open_record_;

    bool unsynced_ = false;
    std::int64_t last_sync_ = 0;  // Monotonic.
    bool failed_ = false;
};

}  // namespace quicksilver
