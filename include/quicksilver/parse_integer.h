#pragma once

#include <charconv>
#include <string_view>
#include <system_error>

namespace quicksilver {

// Parses all of `text` as a decimal integer. Returns false, leaving `value`
// unspecified, if it is malformed or out of range.
template <typename Integer>
bool parse_integer(std::string_view text, Integer& value) {
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc() && result.ptr == end;
}

}  // namespace quicksilver
