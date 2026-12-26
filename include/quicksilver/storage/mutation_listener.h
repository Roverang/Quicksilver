#pragma once

#include <cstdint>
#include <string_view>

namespace quicksilver {

enum class EraseReason {
    kCommand,  // A client deleted the key.
    kExpired,  // Its deadline passed.
    kEvicted,  // It was removed to free memory.
};

// Observes every change to the keyspace. The write-ahead log will implement this.
//
// Each function is called immediately before its change is applied. Applying the
// reported changes in order to an empty map therefore always reproduces the
// keyspace, including the effects of expiration and eviction, which no client
// command mentions. If a function throws, that change does not happen, while the
// changes reported before it remain in effect.
//
// Changes form logical operations, each ended by on_operation_end(). An operation
// is one client command together with the evictions and expirations it caused, or
// one key reclaimed in the background. Recovery must restore all changes of an
// operation or none.
//
// Arguments are only valid during the call. Implementations must not call back
// into the Store.
class MutationListener {
public:
    virtual ~MutationListener() = default;

    // The key now has this value, replacing any earlier value and deadline.
    // `ttl_ms` is the time to live from now, or Store::kNoExpiration. It is a
    // duration because Store deadlines are meaningless after a reboot; a log must
    // convert it to a wall-clock deadline.
    virtual void on_set(std::string_view key, std::string_view value, std::int64_t ttl_ms) = 0;
    // The existing key now expires after ttl_ms.
    virtual void on_expire(std::string_view key, std::int64_t ttl_ms) = 0;
    // The existing key is gone.
    virtual void on_erase(std::string_view key, EraseReason reason) = 0;
    // The changes since the previous call belong together. There may be none.
    virtual void on_operation_end() = 0;
};

}  // namespace quicksilver
