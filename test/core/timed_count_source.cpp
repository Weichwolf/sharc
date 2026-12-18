// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <iostream>
#include <sharc/core.hpp>
#include <string_view>

namespace {
using fixture::check;
using fixture::completed;

constexpr std::uint32_t isa_entry = fixture::code_address;
constexpr std::uint32_t visa_entry = 0x120c00;
constexpr std::uint32_t body_instructions = 5;
constexpr std::uint32_t visa_units = 3;
constexpr std::uint64_t raw_one = 1U << 8;
constexpr std::uint32_t lcntr = 3;
constexpr std::uint32_t tperiod = 4;
constexpr std::uint32_t tcount = 5;
constexpr std::uint32_t px1 = 6;
constexpr std::uint32_t px2 = 2;

struct Fixture {
  unsigned register_code;
  std::uint32_t count;
};

// Programming Reference 2.4, Type 12a and Table 10-2.
constexpr std::array cases{Fixture{.register_code = 0x68, .count = lcntr},
                           Fixture{.register_code = 0x6e, .count = tperiod},
                           Fixture{.register_code = 0x6f, .count = tcount},
                           Fixture{.register_code = 0x6c, .count = px1},
                           Fixture{.register_code = 0x6d, .count = px2}};

constexpr auto instructions(unsigned source, std::uint32_t units) {
  constexpr std::uint64_t register_count = 0x0d0000000000;
  constexpr unsigned source_shift = 32;
  const auto setup = register_count | (std::uint64_t{source} << source_shift) |
                     (std::uint64_t{body_instructions} * units);
  return std::array<std::uint64_t, body_instructions + 2>{setup, fixture::add(0, 0, 1)};
}

struct Entry {
  sharc::InstructionSet format;
  std::uint32_t address;
  std::uint32_t units;

  [[nodiscard]] std::uint32_t end() const { return address + (body_instructions * units); }
};

constexpr std::array entries{
    Entry{.format = sharc::InstructionSet::isa, .address = isa_entry, .units = 1},
    Entry{.format = sharc::InstructionSet::visa, .address = visa_entry, .units = visa_units}};

void seed(sharc::Core &core, const sharc::NativeImage &image, Entry entry, bool running_timer) {
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(entry.address, entry.format);
  auto registers = core.registers();
  registers.lcntr = lcntr;
  registers.tperiod = tperiod;
  registers.tcount = tcount;
  constexpr unsigned px_high_shift = 32;
  registers.px = (std::uint64_t{px2} << px_high_shift) | px1;
  registers.pe[0].data[0][1] = raw_one;
  constexpr std::uint32_t timer_enable = 1U << 5;
  if (running_timer) { registers.mode2 |= timer_enable; }
  core.set_registers(registers);
}

void check_setup(const sharc::Registers &registers, Entry entry, std::uint32_t count) {
  constexpr std::uint32_t counted_loop = 0xef000000;
  const auto head = entry.address + entry.units;
  check(registers.pc == head && registers.lcntr == count && registers.loop_address_depth == 1 &&
            registers.loop_counter_depth == 1 && registers.pc_stack_pointer == 1 &&
            registers.loop_address_stack[0] == (counted_loop | entry.end()) &&
            registers.loop_counter_stack[0] == count && registers.pc_stack[0] == head,
        "The Type 12a setup did not capture the named source in both loop counters");
}

void idle_timer_case(fixture::Program &program,
                     const sharc::NativeImage &image,
                     sharc::ExecutionMode mode,
                     Entry entry,
                     std::uint32_t count) {
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  const auto initial_px = core.registers().px;
  check(completed(core.run(1), 1, 1), "The Type 12a setup did not retire in one clock");
  check_setup(core.registers(), entry, count);
  const auto saved = core.save();
  const auto body = body_instructions * count;
  const auto result = core.run_until(1 + body);
  check(completed(result, body, body), "The counted body reached the wrong cycle boundary");
  const auto final = core.registers();
  check(final.pc == entry.end() + entry.units && final.lcntr == count && final.tperiod == tperiod &&
            final.tcount == tcount && final.px == initial_px && final.pc_stack_pointer == 0 &&
            final.loop_address_depth == 0 && final.loop_counter_depth == 0 &&
            final.pe[0].data[0][0] == count * raw_one,
        "The source changed, the loop frames leaked or the iteration count differed");
  sharc::Core replay(program.memory(), mode);
  (void)replay.install(image, fixture::Program::variant_id);
  replay.restore(saved);
  check(completed(replay.run(body), body, body) && replay.state() == core.state(),
        "Restoring the sampled loop counters changed the counted execution");
}

void active_timer_case(fixture::Program &program,
                       const sharc::NativeImage &image,
                       sharc::ExecutionMode mode,
                       Entry entry) {
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, true);
  constexpr unsigned quiet_edges = 2;
  core.clock_core_timer(quiet_edges);
  const auto before = tcount - quiet_edges;
  check(core.registers().tcount == before, "Owner timer clocks did not advance before the setup");
  check(completed(core.run(1), 1, 1), "The active timer prevented the setup from retiring");
  check_setup(core.registers(), entry, before);
  check(core.registers().tcount == before - 1,
        "The count setup did not sample TCOUNT before its own retiring edge");
}

void wide_period_case(fixture::Program &program,
                      const sharc::NativeImage &image,
                      sharc::ExecutionMode mode,
                      Entry entry) {
  constexpr unsigned wide_count = 0x12340026;
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  auto registers = core.registers();
  registers.tperiod = wide_count;
  core.set_registers(registers);
  check(completed(core.run_until(1), 1, 1),
        "The wide counter source did not reach its setup boundary");
  check_setup(core.registers(), entry, wide_count);
}

void run(Fixture input, sharc::ExecutionMode mode, bool prepare_only) {
  fixture::Program program(instructions(input.register_code, 1));
  sharc::CodeSpan visa;
  for (auto word : instructions(input.register_code, visa_units)) { fixture::append(visa, word); }
  fixture::add_visa_code(program, visa_entry, visa.parcels);
  program.code.variants.front().entries.push_back(visa_entry);
  const auto image = fixture::compile(program.code, mode);
  if (prepare_only) { return; }
  for (auto entry : entries) {
    idle_timer_case(program, image, mode, entry, input.count);
    constexpr unsigned timer_period_register = 0x6e;
    constexpr unsigned timer_count_register = 0x6f;
    if (input.register_code == timer_period_register) {
      wide_period_case(program, image, mode, entry);
    }
    if (input.register_code == timer_count_register) {
      active_timer_case(program, image, mode, entry);
    }
  }
}

}

int main(int argc, char **argv) try {
  const bool prepare_only = argc == 2 && std::string_view{argv[1]} == "--prepare-only";
  for (auto mode : fixture::numeric_modes) {
    for (const auto &one : cases) { run(one, mode, prepare_only); }
  }
  std::cout << "Type 12a loop count sources " << (prepare_only ? "prepared" : "verified") << '\n';
} catch (const std::exception &error) {

  std::cerr << error.what() << '\n';
  return 1;
} catch (...) { return 1; }
