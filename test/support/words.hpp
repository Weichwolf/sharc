// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>

namespace fixture {
// Avoid LLVM 19 SLP truncating large pointer distances in the host test setup.
inline void put_word(volatile std::byte *data, std::uint32_t value) {
  for (unsigned byte = 0; byte < 4; ++byte) {
    data[byte] = static_cast<std::byte>(value >> (byte * 8));
  }
}

inline std::uint32_t get_word(const volatile std::byte *data) {
  std::uint32_t value{};
  for (unsigned byte = 0; byte < 4; ++byte) {
    value |= std::to_integer<std::uint32_t>(data[byte]) << (byte * 8);
  }
  return value;
}
} // namespace fixture
