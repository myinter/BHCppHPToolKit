// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
//
// C++20 <bit> 兼容层：工具库主体要求 C++20，但允许测试/示例在旧标准下
// 编译（IDE 默认标准、C++17 调用方）。C++20 下直接转发 std::bit_*，
// 旧标准下使用编译器内建或 constexpr 回退实现。

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#if defined(__has_include)
#  if __cplusplus >= 202002L && __has_include(<bit>)
#    include <bit>
#    if defined(__cpp_lib_bitops) && __cpp_lib_bitops >= 201907L
#      define BHCPP_HAS_STD_BIT 1
#    endif
#  endif
#endif

namespace bhcpp_bits {

#if defined(BHCPP_HAS_STD_BIT)

using std::bit_ceil;
using std::bit_width;
using std::countr_one;
using std::countr_zero;

#else

template <typename T>
constexpr int countr_zero(T value) noexcept {
    static_assert(std::is_unsigned<T>::value, "countr_zero requires unsigned type");
#if defined(__GNUC__) || defined(__clang__)
    if (value == 0) {
        return static_cast<int>(sizeof(T) * 8);
    }
    return __builtin_ctzll(static_cast<unsigned long long>(value));
#else
    int count = 0;
    const int width = static_cast<int>(sizeof(T) * 8);
    while (count < width && ((value >> count) & T{1}) == 0) {
        ++count;
    }
    return count;
#endif
}

template <typename T>
constexpr int countr_one(T value) noexcept {
    static_assert(std::is_unsigned<T>::value, "countr_one requires unsigned type");
    return countr_zero(static_cast<T>(~value));
}

template <typename T>
constexpr int bit_width(T value) noexcept {
    static_assert(std::is_unsigned<T>::value, "bit_width requires unsigned type");
#if defined(__GNUC__) || defined(__clang__)
    if (value == 0) {
        return 0;
    }
    return 64 - __builtin_clzll(static_cast<unsigned long long>(value));
#else
    int width = 0;
    while (value != 0) {
        ++width;
        value >>= 1;
    }
    return width;
#endif
}

template <typename T>
constexpr T bit_ceil(T value) noexcept {
    static_assert(std::is_unsigned<T>::value, "bit_ceil requires unsigned type");
    if (value <= 1) {
        return T{1};
    }
    return static_cast<T>(T{1} << bit_width(static_cast<T>(value - 1)));
}

#endif  // BHCPP_HAS_STD_BIT

}  // namespace bhcpp_bits
