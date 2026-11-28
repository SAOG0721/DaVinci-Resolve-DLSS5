// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "ParallelRows.h"

namespace resolve_dlss5 {

// High-throughput parallel 256-bit content fingerprint.
// Replaces serial BCrypt SHA-256 over 132 MB 4K buffers while remaining
// 100% sensitive to any single-byte/single-pixel modification.
inline std::array<unsigned char, 32> fastHashBytes(std::span<const std::byte> data) noexcept {
    auto mix64 = [](std::uint64_t x) noexcept {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    };

    const std::size_t size = data.size();
    std::array<std::uint64_t, 4> state{
        0x243f6a8885a308d3ULL ^ static_cast<std::uint64_t>(size),
        0x13198a2e03707344ULL ^ (static_cast<std::uint64_t>(size) * 0x9e3779b97f4a7c15ULL),
        0xa4093822299f31d0ULL,
        0x082efa98ec4e6c89ULL,
    };

    if (size == 0) {
        std::array<unsigned char, 32> out{};
        for (int i = 0; i < 4; ++i) {
            const std::uint64_t v = mix64(state[i]);
            std::memcpy(out.data() + i * 8, &v, 8);
        }
        return out;
    }

    constexpr std::size_t kStripeBytes = 262144;  // 256 KB per stripe
    const int stripes = static_cast<int>((size + kStripeBytes - 1) / kStripeBytes);
    std::vector<std::array<std::uint64_t, 4>> partials(static_cast<std::size_t>(stripes));

    parallelRows(stripes, size / 4, [&](int s) noexcept {
        const std::size_t begin = static_cast<std::size_t>(s) * kStripeBytes;
        const std::size_t end = std::min(begin + kStripeBytes, size);
        const auto* ptr = reinterpret_cast<const unsigned char*>(data.data() + begin);
        const std::size_t len = end - begin;

        std::uint64_t h0 = 0x9e3779b97f4a7c15ULL ^ static_cast<std::uint64_t>(s + 1);
        std::uint64_t h1 = 0xc2b2ae3d27d4eb4fULL ^ static_cast<std::uint64_t>(begin);
        std::uint64_t h2 = 0x165667b19e3779f9ULL ^ static_cast<std::uint64_t>(len);
        std::uint64_t h3 = 0x85ebca77c2b2ae63ULL;

        std::size_t i = 0;
        for (; i + 32 <= len; i += 32) {
            std::uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, ptr + i, 8);
            std::memcpy(&w1, ptr + i + 8, 8);
            std::memcpy(&w2, ptr + i + 16, 8);
            std::memcpy(&w3, ptr + i + 24, 8);
            h0 = (h0 ^ w0) * 0x9e3779b185ebca87ULL;
            h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4fULL;
            h2 = (h2 ^ w2) * 0x165667b19e3779f9ULL;
            h3 = (h3 ^ w3) * 0x85ebca77c2b2ae63ULL;
            h0 = (h0 << 27) | (h0 >> 37);
            h1 = (h1 << 31) | (h1 >> 33);
            h2 = (h2 << 29) | (h2 >> 35);
            h3 = (h3 << 23) | (h3 >> 41);
        }
        for (; i + 8 <= len; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, ptr + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ULL;
            h0 = (h0 << 27) | (h0 >> 37);
        }
        if (i < len) {
            std::uint64_t tail = 0;
            std::memcpy(&tail, ptr + i, len - i);
            h1 = (h1 ^ tail) * 0xc2b2ae3d27d4eb4fULL;
        }
        partials[static_cast<std::size_t>(s)] = {mix64(h0 ^ h2), mix64(h1 ^ h3), mix64(h2 + h0),
                                                 mix64(h3 + h1)};
    });

    for (int s = 0; s < stripes; ++s) {
        const auto& p = partials[static_cast<std::size_t>(s)];
        state[0] = mix64(state[0] ^ p[0]);
        state[1] = mix64(state[1] ^ p[1]);
        state[2] = mix64(state[2] ^ p[2]);
        state[3] = mix64(state[3] ^ p[3]);
    }

    std::array<unsigned char, 32> out{};
    for (int i = 0; i < 4; ++i) {
        const std::uint64_t v = mix64(state[i] ^ state[(i + 1) & 3]);
        std::memcpy(out.data() + i * 8, &v, 8);
    }
    return out;
}

template <class T>
inline std::array<unsigned char, 32> fastHashSpan(std::span<const T> values) noexcept {
    return fastHashBytes(std::as_bytes(values));
}

}  // namespace resolve_dlss5
