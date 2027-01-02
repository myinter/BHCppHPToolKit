// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <bit>
#include <cstddef>

namespace block_pool_detail {
struct BlockSizeClasses {
    static constexpr std::size_t maxBytes = std::size_t{1} << 31;
    static constexpr std::size_t count = 104;
    static constexpr unsigned arithmetic(std::size_t n) noexcept {
        if (n <= 128) return static_cast<unsigned>((n - 1) / 16);
        const unsigned e = std::bit_width(n - 1) - 1;
        return 8 + (e - 7) * 4 + static_cast<unsigned>((n - (std::size_t{1} << e) - 1) >> (e - 2));
    }
    static constexpr std::size_t bytes(unsigned index) noexcept {
        if (index < 8) return (index + 1) * 16;
        const auto e = 7 + (index - 8) / 4;
        return (std::size_t{1} << e) + ((index - 8) % 4 + 1) * (std::size_t{1} << (e - 2));
    }
    static unsigned index(std::size_t n) noexcept {
        // 128 entries, one per 8 bytes; all classes have 16-byte alignment.
        static constexpr auto small = [] {
            std::array<unsigned char, 128> table{};
            for (std::size_t i = 0; i < table.size(); ++i)
                table[i] = static_cast<unsigned char>(arithmetic(i * 8 + 1));
            return table;
        }();
        return n <= 1024 ? small[(n - 1) >> 3] : arithmetic(n);
    }
};
} // namespace block_pool_detail
