#pragma once

#include <algorithm>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <limits>
#include <smallstring.hpp>

namespace forkfs {

using String = small::small_string;

template <std::integral T>
    requires (!std::same_as<T, bool>)
String to_string(T value) {
    char buffer[std::numeric_limits<T>::digits10 + 3];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    return String(buffer, static_cast<std::size_t>(result.ptr - buffer));
}

} // namespace forkfs
