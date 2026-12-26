#include "quicksilver/persistence/wal.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <limits>
#include <system_error>
#include <utility>

#include "quicksilver/byte_buffer.h"
#include "quicksilver/persistence/crc32c.h"

namespace quicksilver {

namespace {

constexpr std::int64_t kSyncIntervalMs = 1000;

// Finished records are written early beyond this size, to bound memory. They are
// still not synced or acknowledged before commit().
constexpr std::size_t kMaxPendingBytes = 1024 * 1024;

constexpr std::size_t kReadChunk = 1024 * 1024;

std::system_error io_error(const std::string& what) {
    return std::system_error(errno, std::generic_category(), what);
}

// Reads a file from a given offset to its end, as a queue of bytes.
class SequentialReader {
public:
    SequentialReader(int fd, std::uint64_t offset, std::uint64_t size)
        : fd_(fd), read_offset_(offset), remaining_(size - offset) {}

    // Unconsumed bytes, whether or not they have been read yet.
    std::uint64_t remaining() const { return remaining_; }

    // Returns the next `count` bytes without consuming them. Requires count <=
    // remaining(). Valid until the next call.
    std::string_view peek(std::size_t count) {
        while (buffer_.size() < count) {
            chunk_.resize(kReadChunk);
            const ssize_t n =
                ::pread(fd_, chunk_.data(), chunk_.size(), static_cast<off_t>(read_offset_));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw io_error("cannot read write-ahead log");
            }
            if (n == 0) {
                throw std::runtime_error("write-ahead log shrank while being read");
            }
            buffer_.append(std::string_view(chunk_.data(), static_cast<std::size_t>(n)));
            read_offset_ += static_cast<std::uint64_t>(n);
        }
        return buffer_.view().substr(0, count);
    }

    void consume(std::size_t count) {
        buffer_.consume(count);
        remaining_ -= count;
    }

    // Consumes everything that is left.
    bool only_zeros_left() {
        while (remaining_ > 0) {
            const auto count =
                static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, kReadChunk));
            const std::string_view bytes = peek(count);
            if (bytes.find_first_not_of('\0') != std::string_view::npos) {
                return false;
            }
            consume(count);
        }
        return true;
    }

private:
    int fd_;
    std::uint64_t read_offset_;
    std::uint64_t remaining_;
    ByteBuffer buffer_;
    std::string chunk_;
};

void write_fully(int fd, std::string_view bytes, std::uint64_t offset) {
    while (!bytes.empty()) {
        const ssize_t n = ::pwrite(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw io_error("cannot write to write-ahead log");
        }
        if (n == 0) {
            errno = EIO;
            throw io_error("cannot write to write-ahead log");
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
        offset += static_cast<std::uint64_t>(n);
    }
}

// A new file survives a power failure only once its directory entry is synced.
void sync_directory_of(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    const std::string directory =
        slash == std::string::npos ? "." : path.substr(0, std::max<std::size_t>(slash, 1));
    const UniqueFd fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!fd || ::fsync(fd.get()) != 0) {
        throw io_error("cannot sync directory " + directory);
    }
}

}  // namespace

Wal::Wal(WalOptions options, Store& store) : options_(std::move(options)) {
    open_and_lock();
    if (file_size_ < wal::kFileHeaderSize) {
        create_header();
    } else {
        replay(store);
    }
    // Recovered records may never have been synced. Clients are about to see their
    // effects, so they must not be able to vanish any more.
    unsynced_ = true;
    sync();
}

void Wal::open_and_lock() {
    file_ = UniqueFd(::open(options_.path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (!file_) {
        throw io_error("cannot open " + options_.path);
    }
    if (::flock(file_.get(), LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) {
            throw std::runtime_error(options_.path + " is in use by another process");
        }
        throw io_error("cannot lock " + options_.path);
    }
    struct stat info {};
    if (::fstat(file_.get(), &info) != 0) {
        throw io_error("cannot inspect " + options_.path);
    }
    if (!S_ISREG(info.st_mode)) {
        throw std::runtime_error(options_.path + " is not a regular file");
    }
    file_size_ = static_cast<std::uint64_t>(info.st_size);
}

void Wal::create_header() {
    const std::string header = wal::encode_file_header();
    // A shorter file is acceptable only if creating it was interrupted.
    SequentialReader reader(file_.get(), 0, file_size_);
    const auto existing = static_cast<std::size_t>(file_size_);
    if (reader.peek(existing) != std::string_view(header).substr(0, existing) &&
        !reader.only_zeros_left()) {
        throw WalCorruption(options_.path + " is not a Quicksilver write-ahead log");
    }
    write_fully(file_.get(), header, 0);
    file_size_ = header.size();
    if (::fsync(file_.get()) != 0) {
        throw io_error("cannot sync " + options_.path);
    }
    sync_directory_of(options_.path);
}

void Wal::replay(Store& store) {
    SequentialReader reader(file_.get(), 0, file_size_);
    switch (wal::check_file_header(reader.peek(wal::kFileHeaderSize))) {
        case wal::FileHeaderStatus::kValid:
            break;
        case wal::FileHeaderStatus::kNotAWal:
            throw WalCorruption(options_.path + " is not a Quicksilver write-ahead log");
        case wal::FileHeaderStatus::kUnsupportedVersion:
            throw WalCorruption(options_.path + " uses an unsupported format version");
    }
    reader.consume(wal::kFileHeaderSize);

    const std::int64_t clock_offset = options_.monotonic_clock() - options_.wall_clock();
    std::uint64_t offset = wal::kFileHeaderSize;  // Start of the current record.
    const auto corrupt = [&](const std::string& problem) {
        return WalCorruption(options_.path + " is corrupted at byte " + std::to_string(offset) +
                             ": " + problem);
    };
    // Applies the next record. Returns false at the end or at an incomplete record.
    const auto replay_record = [&] {
        if (reader.remaining() < wal::kRecordHeaderSize) {
            return false;
        }
        const auto header = wal::decode_record_header(reader.peek(wal::kRecordHeaderSize));
        if (!header) {
            // After a power failure a file may have grown without its new data
            // having been written, which reads as zeros.
            if (reader.only_zeros_left()) {
                return false;
            }
            throw corrupt("record header checksum mismatch");
        }
        if (header->sequence != next_sequence_) {
            throw corrupt("expected record " + std::to_string(next_sequence_) + ", found " +
                          std::to_string(header->sequence));
        }
        if (header->payload_size > wal::kMaxPayloadSize) {
            throw corrupt("record too large");
        }
        const std::size_t record_size = wal::kRecordHeaderSize + header->payload_size;
        if (reader.remaining() < record_size) {
            return false;
        }
        const std::string_view payload =
            reader.peek(record_size).substr(wal::kRecordHeaderSize);
        if (crc32c(payload) != header->payload_crc) {
            throw corrupt("record payload checksum mismatch");
        }
        // Decoded completely before anything is applied.
        const auto changes = wal::decode_changes(payload);
        if (!changes) {
            throw corrupt("malformed record");
        }
        for (const wal::Change& change : *changes) {
            apply(store, change, clock_offset, offset);
        }
        reader.consume(record_size);
        offset += record_size;
        ++next_sequence_;
        ++report_.operations;
        return true;
    };

    try {
        while (replay_record()) {
        }
    } catch (const WalCorruption& e) {
        if (!options_.repair) {
            throw;
        }
        report_.corruption = e.what();
        save_and_cut_tail(offset);
        return;
    }
    if (offset != file_size_) {
        report_.incomplete_bytes = file_size_ - offset;
        truncate(offset);
    }
}

void Wal::apply(Store& store, const wal::Change& change, std::int64_t clock_offset,
                std::uint64_t record_offset) const {
    std::optional<std::int64_t> deadline;
    if (change.deadline_unix_ms) {
        // The bounds only matter for deadlines that this program never writes.
        deadline = std::clamp<std::int64_t>(*change.deadline_unix_ms, 0,
                                            std::numeric_limits<std::int64_t>::max() / 4 * 3) +
                   clock_offset;
    }
    bool applied = true;
    switch (change.type) {
        case wal::Change::Type::kSet:
            store.restore_set(std::string(change.key), std::string(change.value), deadline);
            break;
        case wal::Change::Type::kExpire:
            applied = store.restore_expire(change.key, *deadline);
            break;
        case wal::Change::Type::kErase:
            applied = store.restore_erase(change.key);
            break;
    }
    if (!applied) {
        // The checksums are right, so this is a bug or a foreign log rather than disk
        // damage. Not a WalCorruption, because it must not be repaired: part of the
        // record may have been applied already.
        throw std::runtime_error(options_.path + " is inconsistent at byte " +
                                 std::to_string(record_offset) +
                                 ": record changes a missing key");
    }
}

void Wal::save_and_cut_tail(std::uint64_t offset) {
    report_.discarded_path = options_.path + ".discarded-" + std::to_string(offset);
    const UniqueFd out(::open(report_.discarded_path.c_str(),
                              O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (!out) {
        throw io_error("cannot create " + report_.discarded_path);
    }
    SequentialReader reader(file_.get(), offset, file_size_);
    report_.corrupt_bytes = reader.remaining();
    std::uint64_t written = 0;
    while (reader.remaining() > 0) {
        const auto count =
            static_cast<std::size_t>(std::min<std::uint64_t>(reader.remaining(), kReadChunk));
        write_fully(out.get(), reader.peek(count), written);
        reader.consume(count);
        written += count;
    }
    if (::fsync(out.get()) != 0) {
        throw io_error("cannot sync " + report_.discarded_path);
    }
    sync_directory_of(report_.discarded_path);
    truncate(offset);
}

void Wal::truncate(std::uint64_t size) {
    if (::ftruncate(file_.get(), static_cast<off_t>(size)) != 0) {
        throw io_error("cannot truncate " + options_.path);
    }
    file_size_ = size;
}

void Wal::on_set(std::string_view key, std::string_view value, std::int64_t ttl_ms) {
    wal::Change change{wal::Change::Type::kSet, key, value, std::nullopt};
    if (ttl_ms != Store::kNoExpiration) {
        change.deadline_unix_ms = options_.wall_clock() + ttl_ms;
    }
    add_change(change);
}

void Wal::on_expire(std::string_view key, std::int64_t ttl_ms) {
    add_change({wal::Change::Type::kExpire, key, {}, options_.wall_clock() + ttl_ms});
}

void Wal::on_erase(std::string_view key, EraseReason reason) {
    add_change({wal::Change::Type::kErase, key, {}, std::nullopt, reason});
}

void Wal::add_change(const wal::Change& change) {
    check_usable();
    if (!open_record_) {
        open_record_ = pending_.size();
        pending_.append(wal::kRecordHeaderSize, '\0');  // Filled in at the end.
    }
    wal::encode_change(pending_, change);
}

void Wal::on_operation_end() {
    if (!open_record_) {
        return;
    }
    const std::string_view payload =
        std::string_view(pending_).substr(*open_record_ + wal::kRecordHeaderSize);
    if (payload.size() > wal::kMaxPayloadSize) {
        failed_ = true;
        throw std::length_error("operation too large for the write-ahead log");
    }
    wal::encode_record_header(&pending_[*open_record_], payload, next_sequence_);
    ++next_sequence_;
    open_record_.reset();
    if (pending_.size() >= kMaxPendingBytes) {
        write_pending();
    }
}

void Wal::commit() {
    assert(!open_record_);
    check_usable();
    write_pending();
    if (options_.sync == SyncPolicy::kAlways || ms_until_sync() == 0) {
        sync();
    }
}

void Wal::commit_and_sync() {
    assert(!open_record_);
    check_usable();
    write_pending();
    sync();
}

std::optional<std::int64_t> Wal::ms_until_sync() const {
    if (options_.sync != SyncPolicy::kEverySecond || !unsynced_) {
        return std::nullopt;
    }
    return std::max<std::int64_t>(0, last_sync_ + kSyncIntervalMs - options_.monotonic_clock());
}

void Wal::write_pending() {
    if (pending_.empty()) {
        return;
    }
    try {
        write_fully(file_.get(), pending_, file_size_);
    } catch (const std::system_error&) {
        failed_ = true;
        // Try to leave no partial record. If this fails too, recovery will drop it.
        [[maybe_unused]] const int ignored =
            ::ftruncate(file_.get(), static_cast<off_t>(file_size_));
        throw;
    }
    file_size_ += pending_.size();
    unsynced_ = true;
    if (pending_.capacity() > 2 * kMaxPendingBytes) {
        std::string().swap(pending_);
    } else {
        pending_.clear();
    }
}

void Wal::sync() {
    if (!unsynced_) {
        return;
    }
    if (::fdatasync(file_.get()) != 0) {
        // Must not be retried: the kernel may have dropped the unwritten pages and
        // would then report success for data that is lost.
        failed_ = true;
        throw io_error("cannot sync write-ahead log");
    }
    unsynced_ = false;
    last_sync_ = options_.monotonic_clock();
}

void Wal::check_usable() const {
    if (failed_) {
        throw std::logic_error("write-ahead log used after a failure");
    }
}

}  // namespace quicksilver
