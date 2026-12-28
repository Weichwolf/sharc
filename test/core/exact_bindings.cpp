// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <ratio>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <string_view>
#include <utility>

namespace {
using fixture::check;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t first = 0x100, second = 0x180, ram = 0x91000;
constexpr std::uint32_t banks = 16, storage = 32;
constexpr std::uint32_t primary = 7, alternate = 8;
constexpr std::uint64_t load = 0xa00000000000 | ram, store = 0xa10000000000 | (ram + 1);
constexpr std::uint64_t jump = 0x063e00000000;
constexpr unsigned instructions = 3, clocks = 6;
constexpr std::array outbound{load, store, jump | second};
constexpr std::array inbound{load, store, jump | first};

struct Fixture {
  fixture::Program program{outbound, first};
  std::array<std::array<std::uint32_t, 2>, banks> data{};

  Fixture() {
    auto &variant = program.code.variants.front();
    variant.layout.ordinary_regions = true;
    variant.owner_boundaries = {second};
    for (unsigned bank = 0; bank < banks; ++bank) {
      auto region = fixture::normal_region(ram + (2 * bank), 2, storage + bank);
      variant.layout.regions.push_back(region);
      region.space = sharc::MemorySpace::program;
      variant.layout.regions.push_back(region);
    }
    // The second entry uses the same addresses with the reverse bank order.
    const auto offset = program.bytes.size();
    fixture::Program next(inbound, second);
    program.bytes.insert(program.bytes.end(), next.bytes.begin(), next.bytes.end());
    auto target = variant;
    target.id = alternate;
    target.entries = {second};
    target.owner_boundaries = {first};
    target.spans = next.code.variants.front().spans;
    for (auto &region : target.layout.regions) {
      if (region.storage_id == fixture::Program::storage_id) {
        region.first = second;
        region.byte_offset = offset;
      } else {
        region.storage_id = (storage * 2) + banks - 1 - region.storage_id;
      }
    }
    program.code.variants.push_back(std::move(target));
  }

  sharc::Memory memory() {
    auto memory = program.memory();
    for (unsigned bank = 0; bank < banks; ++bank) {
      memory.regions.push_back({.storage_id = storage + bank,
                                .bytes = std::as_writable_bytes(std::span(data.at(bank)))});
    }
    return memory;
  }
};

void issue(sharc::Core &core, const sharc::NativeImage &image, unsigned variant) {
  const auto next = variant == primary ? second : first;
  (void)core.install(image, variant);
  const auto deadline = core.state().progress.base_cycles + clocks + 1;
  const auto result = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(result.before_owner_io && fixture::completed(result, instructions, clocks) &&
            core.state().registers.pc == next,
        "Wrong continuation or progress after binding");
}

void qualify(sharc::ExecutionMode mode) {
  Fixture a;
  Fixture b;
  const sharc::CompileOptions config{.mode = mode, .callbacks = {}, .owner_io_boundaries = true};
  const auto image = sharc::Core::compile(a.program.code, config);
  // Same variant number, separately compiled image, different physical bank.
  auto independent = a.program.code;
  independent.variants.resize(1);
  constexpr unsigned other = 3;
  independent.variants.front().layout.regions.at(1).storage_id = storage + other;
  const auto separate = sharc::Core::compile(independent, config);
  sharc::Core core(a.memory(), mode);
  sharc::Core peer(b.memory(), mode);
  core.reset(first);
  peer.reset(first);
  constexpr auto marker = 0x12345678U;
  for (auto index : {0U, 1U, 2U}) {
    a.data.front()[0] = marker + index;
    a.data.back()[0] = marker - index;
    b.data.front()[0] = index + 1;
    issue(core, image, primary);
    issue(peer, image, primary);
    issue(core, image, alternate);
    issue(peer, image, alternate);
    check(a.data.front()[1] == marker + index && a.data.back()[1] == marker - index &&
              b.data.front()[1] == index + 1 && b.data.back()[1] == 0,
          "Variant or processor picked stale RAM");
  }
  a.data.at(other)[0] = marker;
  issue(core, separate, primary);
  check(a.data.at(other)[1] == marker, "Different image reused another image's layout");
  issue(core, image, alternate);
  core.set_memory(b.memory());
  b.data.front()[0] = marker;
  issue(core, image, primary);
  check(b.data.front()[1] == marker && a.data.front()[1] == marker + 2,
        "Memory replacement left stale pointers");
  issue(core, image, alternate);
  const auto saved = core.save();
  auto &byte = b.program.bytes.at(fixture::Program::word_bytes);
  byte ^= std::byte{1};
  bool refused = false;
  try {
    (void)core.install(image, primary);
  } catch (const sharc::PreparationError &error) {
    const auto &fault = error.fault();
    refused = fault.reason == sharc::FaultReason::invalid_image && fault.address == first + 1;
  }
  check(refused, "A repeated installation must identify the changed second word");
  const auto run = core.run(1);
  check(run.has_fault && run.fault.reason == sharc::FaultReason::unprepared,
        "A failed code check retained executable code");
  byte ^= std::byte{1};
  core.restore(saved);
  issue(core, image, primary);
  auto short_bank = b.memory();
  short_bank.regions.back().bytes = short_bank.regions.back().bytes.first(1);
  core.set_memory(short_bank);
  fixture::throws<sharc::PreparationError>([&] { (void)core.install(image, alternate); },
                                           "Replacement with truncated RAM was accepted");
}

void callback_code(sharc::ExecutionMode mode) {
  constexpr std::uint64_t nop = 0;
  fixture::Program program(std::array{nop});
  auto &layout = program.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.front().initialized = false;
  const auto image = fixture::compile(program.code, mode);
  const auto memory = [](unsigned &reads) {
    return sharc::Memory{.regions = {},
                         .io = {.owner = &reads,
                                .read = [](void *owner,
                                           sharc::MemorySpace space,
                                           sharc::MemoryView view,
                                           std::uint32_t pc,
                                           std::uint64_t &word) noexcept {
                                  if (space != sharc::MemorySpace::program ||
                                      view != sharc::MemoryView::instruction || pc != first) {
                                    return false;
                                  }
                                  ++*static_cast<unsigned *>(owner);
                                  word = nop;
                                  return true;
                                }}};
  };
  unsigned old_reads{};
  unsigned new_reads{};
  sharc::Core core(memory(old_reads), mode);
  core.reset(first);
  (void)core.install(image, primary);
  (void)core.install(image, primary);
  core.set_memory(memory(new_reads));
  (void)core.install(image, primary);
  check(old_reads == 2 && new_reads == 1,
        "Code checks must call the current owner on every install");
}

void measure() {
  Fixture fixture;
  const sharc::CompileOptions config{.callbacks = {}, .owner_io_boundaries = true};
  const auto begin = Clock::now();
  const auto image = sharc::Core::compile(fixture.program.code, config);
  const auto prep = std::chrono::duration<double>(Clock::now() - begin);
  std::cout << "preparation_s=" << prep.count() << " native_bytes=" << image.report().native_bytes
            << " bitcode_bytes="
            << sharc::Core::lower(fixture.program.code, config).bitcode().size() << '\n';
  constexpr unsigned repetitions = 10;
  constexpr unsigned pairs = 16384;
  constexpr auto total = instructions * 2 * pairs;
  for (unsigned trial = 0; trial < repetitions; ++trial) {
    sharc::Core core(fixture.memory());
    core.reset(first);
    fixture.data.front()[0] = trial + 1;
    fixture.data.back()[0] = trial + 2;
    const auto start = Clock::now();
    for (unsigned i = 0; i < pairs; ++i) {
      issue(core, image, primary);
      issue(core, image, alternate);
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    check(core.state().progress ==
                  sharc::Progress{.instructions = total,
                                  .base_cycles = std::uint64_t{clocks} * 2 * pairs} &&
              fixture.data.front()[1] == trial + 1 && fixture.data.back()[1] == trial + 2,
          "Wrong alternating outputs");
    if (trial != 0) {
      std::cout << "guest_instructions=" << total << " installations=" << 2 * pairs
                << " ns_per_gi=" << elapsed.count() / total << '\n';
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    if (argc == 2 && std::string_view{argv[1]} == "--measure") {
      measure();
      return;
    }
    for (const auto mode : fixture::numeric_modes) {
      qualify(mode);
      callback_code(mode);
    }
  });
}
