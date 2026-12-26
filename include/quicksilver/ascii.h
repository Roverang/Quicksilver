#pragma once

#include <algorithm>
#include <string_view>

namespace quicksilver {

// Compares ignoring the case of ASCII letters, regardless of locale.
// `lowercase` must not contain uppercase letters.
inline bool equals_ignoring_case(std::string_view text, std::string_view lowercase) {
    return std::equal(text.begin(), text.end(), lowercase.begin(), lowercase.end(),
                      [](char a, char b) {
                          return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
                      });
}

}  // namespace quicksilver
