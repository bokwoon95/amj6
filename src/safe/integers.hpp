#pragma once

#include <concepts>
#include <limits>

namespace amj::safe {

// Check mathematical results against T's bounds without performing unsafe
// arithmetic. Both operands must have the same integral type, excluding bool.

template <std::integral T>
    requires(!std::same_as<T, bool>)
constexpr bool addOutOfRange(T a, T b) noexcept {
    if constexpr (std::unsigned_integral<T>) {
        return a > std::numeric_limits<T>::max() - b;
    } else {
        return (b > 0 && a > std::numeric_limits<T>::max() - b) ||
               (b < 0 && a < std::numeric_limits<T>::lowest() - b);
    }
}

template <std::integral T>
    requires(!std::same_as<T, bool>)
constexpr bool subtractOutOfRange(T a, T b) noexcept {
    if constexpr (std::unsigned_integral<T>) {
        return a < b;
    } else {
        return (b < 0 && a > std::numeric_limits<T>::max() + b) ||
               (b > 0 && a < std::numeric_limits<T>::lowest() + b);
    }
}

template <std::integral T>
    requires(!std::same_as<T, bool>)
constexpr bool multiplyOutOfRange(T a, T b) noexcept {
    if constexpr (std::unsigned_integral<T>) {
        return b != 0 && a > std::numeric_limits<T>::max() / b;
    } else {
        if (a > 0 && b > 0) {
            return a > std::numeric_limits<T>::max() / b;
        }
        if (a < 0 && b < 0) {
            return a < std::numeric_limits<T>::max() / b;
        }
        if (a > 0 && b < 0) {
            return b < std::numeric_limits<T>::lowest() / a;
        }
        if (a < 0 && b > 0) {
            return a < std::numeric_limits<T>::lowest() / b;
        }
        return false;
    }
}

// Division by zero is a separate error: callers must check it independently.
// This returns false for a zero divisor. Integer division cannot underflow.
template <std::integral T>
    requires(!std::same_as<T, bool>)
constexpr bool divideOutOfRange(T a, T b) noexcept {
    if constexpr (std::unsigned_integral<T>) {
        return false;
    } else {
        return a == std::numeric_limits<T>::lowest() && b == -1;
    }
}

} // namespace amj::safe
