#pragma once

#include <string>
#include <string_view>

#include "quicksilver/storage/store.h"

namespace quicksilver {

// The text of an INFO reply. `section` is "memory", "stats", "keyspace", or empty,
// "all", "default" or "everything" for all of them, in any case. Unknown sections
// give an empty text, as in Redis.
std::string format_info(const StoreStats& stats, std::string_view section);

}  // namespace quicksilver
