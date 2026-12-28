// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#if defined(__linux__)
#include <array>
#include <cerrno>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>
#endif

namespace bench {
struct Counts {
  std::uint64_t instructions{}, cycles{}, enabled{}, running{};
};

#if defined(__linux__)
class Counters {
public:
  Counters() {
    constexpr std::array events{PERF_COUNT_HW_INSTRUCTIONS, PERF_COUNT_HW_CPU_CYCLES};
    for (std::size_t i = 0; i < events.size(); ++i) {
      perf_event_attr event{};
      event.size = sizeof(event);
      event.type = PERF_TYPE_HARDWARE;
      event.config = events[i];
      event.disabled = i == 0;
      event.pinned = i == 0;
      event.exclude_kernel = 1;
      event.exclude_hv = 1;
      event.read_format =
          PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
      const auto fd = syscall(SYS_perf_event_open, &event, 0, -1, fds_[0], PERF_FLAG_FD_CLOEXEC);
      if (fd < 0) {
        const int error = errno;
        close_all();
        throw std::system_error(error, std::generic_category(), "perf_event_open");
      }
      fds_[i] = static_cast<int>(fd);
    }
  }

  ~Counters() { close_all(); }

  Counters(const Counters &) = delete;
  Counters &operator=(const Counters &) = delete;
  Counters(Counters &&) = delete;
  Counters &operator=(Counters &&) = delete;

  void start() {
    control(PERF_EVENT_IOC_RESET);
    baseline_ = read(); // RESET does not reset the lifetime enabled/running times.
    control(PERF_EVENT_IOC_ENABLE);
  }

  Counts stop() {
    control(PERF_EVENT_IOC_DISABLE);
    const auto end = read();
    Counts result{.instructions = end.values[0],
                  .cycles = end.values[1],
                  .enabled = end.enabled - baseline_.enabled,
                  .running = end.running - baseline_.running};
    if (result.running == 0 || result.enabled != result.running || result.instructions == 0 ||
        result.cycles == 0) {
      throw std::runtime_error("hardware counter group did not run completely and unscaled");
    }
    return result;
  }

private:
  struct Group {
    std::uint64_t count{}, enabled{}, running{};
    std::array<std::uint64_t, 2> values{};
  };

  void close_all() noexcept {
    for (const auto fd : fds_) {
      if (fd >= 0) { (void)::close(fd); }
    }
  }

  void control(unsigned long operation) {
    if (ioctl(fds_[0], operation, PERF_IOC_FLAG_GROUP) != 0) {
      throw std::system_error(errno, std::generic_category(), "perf group control");
    }
  }

  [[nodiscard]] Group read() const {
    Group result;
    if (::read(fds_[0], &result, sizeof(result)) != sizeof(result) || result.count != fds_.size()) {
      throw std::runtime_error("incomplete hardware counter group read");
    }
    return result;
  }

  std::array<int, 2> fds_{-1, -1};
  Group baseline_;
};
#elif defined(__APPLE__) && defined(__aarch64__)
// Optional Darwin per-thread counters. The call is outside the public SDK.
// Keep the timing-only path available on systems without the symbol.
extern "C" int thread_selfcounts(std::uint32_t, void *, std::size_t) __attribute__((weak_import));

class Counters {
public:
  static bool available() { return thread_selfcounts != nullptr; }

  void start() {
    if (available()) { before_ = read(); }
  }

  [[nodiscard]] Counts stop() const {
    if (!available()) { return {}; }
    const auto end = read();
    if (end.instructions <= before_.instructions || end.cycles <= before_.cycles) {
      throw std::runtime_error("Darwin thread counters did not advance");
    }
    return {.instructions = end.instructions - before_.instructions,
            .cycles = end.cycles - before_.cycles};
  }

private:
  struct Snapshot {
    std::uint64_t instructions{}, cycles{};
  };

  static Snapshot read() {
    constexpr std::uint32_t instruction_cycle_pair = 1;
    Snapshot snapshot;
    if (thread_selfcounts(instruction_cycle_pair, &snapshot, sizeof(snapshot)) != 0) {
      throw std::runtime_error("Darwin thread counter read failed");
    }
    return snapshot;
  }

  Snapshot before_;
};
#else
class Counters {
public:
  void start() {}

  static Counts stop() { return {}; }
};
#endif
} // namespace bench
