// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <optional>

namespace sharc::detail {

inline constexpr std::uint32_t timer_enable = 1U << 5;
inline constexpr std::uint8_t timer_high = 4;
inline constexpr std::uint8_t timer_low = 32;

class CoreTimer {
public:
  [[nodiscard]] bool clocking() const noexcept { return enabled_ || enable_latency_ != 0; }

  [[nodiscard]] std::optional<unsigned> pulse_clocks() const noexcept {
    return pulse_clocks_ != 0 ? std::optional<unsigned>{pulse_clocks_} : std::nullopt;
  }

  void write_count_at_edge() noexcept {
    age_pulse(1);
    if (enable_latency_ == 0) { return; }
    if (--enable_latency_ == 0) { enabled_ = !enabled_; }
  }

  void replace_enable(bool enabled) noexcept {
    enabled_ = enabled;
    enable_latency_ = 0;
  }

  void program_enable(bool enabled) noexcept {
    constexpr unsigned start_latency = 2;
    constexpr unsigned stop_latency = 1;
    if (enabled_ == enabled) {
      enable_latency_ = 0;
      return;
    }
    enable_latency_ = enabled ? start_latency : stop_latency;
  }

  [[nodiscard]] std::optional<std::uint64_t> expiry_in(std::uint32_t count,
                                                       std::uint32_t period) const noexcept {
    if (!clocking() || (enabled_ && enable_latency_ != 0)) { return std::nullopt; }
    const auto active_clocks = count == 0 ? std::uint64_t{period} + 1 : count;
    return enabled_ ? active_clocks : active_clocks + enable_latency_ - 1;
  }

  [[nodiscard]] bool
  clock(std::uint64_t edges, std::uint32_t &count, std::uint32_t period) noexcept {
    age_pulse(edges);
    if (enable_latency_ == 0) { return enabled_ && count_edges(edges, count, period); }
    if (edges < enable_latency_) {
      enable_latency_ -= static_cast<unsigned>(edges);
      return enabled_ && count_edges(edges, count, period);
    }
    const auto preceding = enable_latency_ - 1;
    enable_latency_ = 0;
    enabled_ = !enabled_;
    // The edge that settles TIMEN already uses the new enable state.
    if (enabled_) { return count_edges(edges - preceding, count, period); }
    const auto expired = count_edges(preceding, count, period);
    if (expired) { age_pulse(edges - preceding); }
    return expired;
  }

private:
  // The ADSP-21489 pin's nominal digital pulse is four PCLKs at CCLK/2.
  static constexpr std::uint8_t pulse_width = 8;

  void age_pulse(std::uint64_t edges) noexcept {
    pulse_clocks_ =
        edges < pulse_clocks_ ? static_cast<std::uint8_t>(pulse_clocks_ - edges) : std::uint8_t{};
  }

  [[nodiscard]] bool
  count_edges(std::uint64_t edges, std::uint32_t &count, std::uint32_t period) noexcept {
    if (edges == 0) { return false; }
    if (count == 0) {
      count = period;
      --edges;
      if (period == 0) {
        pulse_clocks_ = pulse_width;
        return true;
      }
    }
    if (edges < count) {
      count -= static_cast<std::uint32_t>(edges);
      return false;
    }
    edges -= count;
    const auto position = edges % (std::uint64_t{period} + 1);
    count = position == 0 ? 0U : period - static_cast<std::uint32_t>(position - 1);
    pulse_clocks_ = pulse_width;
    age_pulse(position);
    return true;
  }

  bool enabled_{};
  std::uint8_t pulse_clocks_{};
  unsigned enable_latency_{};
};

} // namespace sharc::detail
