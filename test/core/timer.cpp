// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <utility>

namespace {
using fixture::check;
using fixture::completed;

constexpr std::uint64_t nop = 0;
constexpr std::uint64_t idle = 0x008000000000;
constexpr std::uint64_t rti = 0x0b3e00000000;
constexpr std::uint64_t enable = 0x140400000020;  // BIT SET MODE2 TIMEN.
constexpr std::uint64_t disable = 0x142400000020; // BIT CLR MODE2 TIMEN.
constexpr unsigned period_register = 0x6e;
constexpr unsigned count_register = 0x6f;
constexpr std::uint32_t high_mask = 1U << 4;
constexpr std::uint32_t low_mask = 1U << 22;
constexpr std::uint32_t interrupt_enable = 1U << 12;
constexpr sharc::InterruptRequest high{.source = 4, .vector = 0x8c010};
constexpr sharc::InterruptRequest low{.source = 32, .vector = 0x8c080};

void programmed_timer(sharc::ExecutionMode mode) {
  constexpr std::uint64_t read_count = 0x76ff81800000; // R3 = TCOUNT.
  constexpr std::uint64_t readback = 0x200;
  constexpr unsigned period = 5;
  constexpr unsigned pulse_width = 8;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::array words{fixture::immediate(period_register, period),
                             fixture::immediate(count_register, 2),
                             enable,
                             nop,
                             read_count,
                             fixture::immediate(count_register, 1),
                             nop,
                             nop,
                             disable,
                             nop,
                             nop};
  fixture::Program program(words);
  sharc::CodeSpan parcel_code;
  for (auto word : words) { fixture::append(parcel_code, word); }
  fixture::add_visa_code(program, visa, parcel_code.parcels);
  program.code.variants.front().entries.push_back(visa);
  const auto native = fixture::compile(program.code, mode);
  for (auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(entry, set);
    check(completed(core.run(3), 3, 3) && core.registers().tcount == 2 &&
              core.timer_expiry_in() == 3,
          "TIMEN changed the counter before the two-clock enable effect");
    const auto enable_pending = core.save();
    check(completed(core.run_until(5), 2, 2) && core.registers().tcount == 1 &&
              core.registers().pe[0].data[0][3] == readback,
          "TCOUNT on the enable edge did not read its previous value");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == 1 &&
              core.registers().irptl == 0 && !core.timer_output_clocks(),
          "Explicit same-value TCOUNT write failed to suppress expiry");
    const auto expired = core.run(16);
    check(completed(expired, 1, 1) && expired.execution == sharc::ExecutionState::yielded &&
              core.registers().tcount == 0 && core.registers().irptl == (high_mask | low_mask) &&
              core.timer_output_clocks() == pulse_width,
          "TCOUNT expiry did not stop before reload and latch both sources");
    const auto after_expiry = core.state();
    core.restore(enable_pending);
    check(!core.timer_output_clocks(), "A pending TIMEN snapshot gained an output pulse");
    check(completed(core.run(16), 4, 4) && core.state() == after_expiry &&
              core.timer_output_clocks() == pulse_width,
          "Restored TIMEN latency or TCOUNT retirement changed");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == period &&
              core.timer_output_clocks() == pulse_width - 1,
          "TCOUNT did not reload on the clock following expiry");
    check(completed(core.run(3), 3, 3) && core.registers().tcount == period - 1 &&
              !core.timer_expiry_in() && core.timer_output_clocks() == pulse_width - 4,
          "Timer did not stop at the one-clock disable boundary");
    core.reset(entry, set);
    check(core.registers().tcount == period - 1 && core.registers().tperiod == period &&
              !core.timer_expiry_in() && core.registers().irptl == 0 && !core.timer_output_clocks(),
          "Reset did not stop the timer and retain its count and period registers");
  }
}

void timer_mode_transfers(sharc::ExecutionMode mode) {
  constexpr unsigned mode2_register = 0x74;
  constexpr auto timer_enable = 1U << 5;
  constexpr auto cache_disable = 1U << 4;
  constexpr auto external_cache_disable = 1U << 6;
  constexpr auto simd = 1U << 21;
  constexpr auto az = 1U;
  constexpr auto reserved = 0x42000000U;
  constexpr auto invalid = fixture::immediate(mode2_register, external_cache_disable);
  constexpr std::uint64_t predicated = 0x70013a000000; // IF EQ MODE2 = R2.
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::array words{
      fixture::immediate(mode2_register, timer_enable), predicated, nop, predicated, nop, invalid};
  fixture::Program program(words);
  sharc::CodeSpan parcel_code;
  for (auto word : words) { fixture::append(parcel_code, word); }
  fixture::add_visa_code(program, visa, parcel_code.parcels);
  program.code.variants.front().entries.push_back(visa);
  const auto native = fixture::compile(program.code, mode);
  for (auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(entry, set);
    auto initial = core.registers();
    initial.mode1 = simd;
    initial.mode2 = reserved;
    initial.pe[1].astat = az;
    initial.pe[0].data[0][2] = std::uint64_t{cache_disable} << 8;
    initial.tcount = 3;
    core.set_registers(initial);
    check(completed(core.run(2), 2, 2) && core.registers().mode2 == (reserved | timer_enable) &&
              core.registers().tcount == 3,
          "Immediate TIMEN write or untaken PEx transfer changed timer timing");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == 2,
          "Immediate TIMEN write did not start the timer on the second clock");
    auto selected = core.registers();
    selected.pe[0].astat = az;
    selected.pe[0].data[0][2] = 0;
    core.set_registers(selected);
    const auto pending = core.save();
    check(completed(core.run(1), 1, 1) && core.registers().mode2 == reserved &&
              core.registers().tcount == 1,
          "Selected MODE2 transfer did not publish TIMEN clear before its effect");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == 1 && !core.timer_expiry_in() &&
              core.registers().irptl == 0,
          "MODE2 register transfer did not stop the timer on the next clock");
    const auto stopped = core.state();
    core.restore(pending);
    check(completed(core.run(2), 2, 2) && core.state() == stopped,
          "The MODE2 register transfer changed on snapshot replay");
    const auto refusal = core.run(1);
    check(refusal.has_fault && refusal.fault.address == stopped.registers.pc &&
              refusal.fault.instruction == invalid && refusal.progress == sharc::Progress{} &&
              core.registers() == stopped.registers,
          "Unsupported MODE2 changes did not stop before timer or cache effects");
  }
}

void timer_mode_internal_dm(sharc::ExecutionMode mode) {
  constexpr std::uint64_t read_mode = 0x107400000000;
  constexpr std::uint32_t dm = 0x92000;
  constexpr std::uint32_t external = 0x200000;
  constexpr auto timer_enable = 1U << 5;
  constexpr auto external_cache_disable = 1U << 6;
  constexpr auto reserved = 0x42000000U;
  constexpr auto simd = 1U << 21;
  constexpr auto count = 7U;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t ram_id = 47;
  constexpr auto refused_control = read_mode | (dm + 2);
  constexpr std::array words{read_mode | dm, nop, nop, read_mode | (dm + 1), nop, refused_control};
  const fixture::Program denied_program(std::array{read_mode | external});
  const auto denied =
      fixture::refusal(denied_program.code, "An external MODE2 memory load was accepted");
  check(denied.address == fixture::code_address && denied.instruction == (read_mode | external),
        "External MODE2 load refusal lost its issuing instruction");

  fixture::Program program(words);
  sharc::CodeSpan parcel_code;
  for (const auto word : words) { fixture::append(parcel_code, word); }
  fixture::add_visa_code(program, visa, parcel_code.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa);
  std::array<std::uint32_t, 3> ram{timer_enable, 0U, external_cache_disable};
  variant.layout.regions.push_back(fixture::normal_region(dm, ram.size(), ram_id));
  const auto native = fixture::compile(program.code, mode);
  for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(ram))), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    core.reset(entry, set);
    auto initial = core.registers();
    initial.mode1 = simd;
    initial.mode2 = reserved;
    initial.tcount = count;
    core.set_registers(initial);
    const auto before = core.save();
    check(completed(core.run(1), 1, 1) && core.registers().mode2 == (reserved | timer_enable) &&
              core.registers().tcount == count && core.timer_expiry_in() == count + 1,
          "The absolute DM load did not publish TIMEN without advancing TCOUNT");
    const auto pending = core.save();
    check(completed(core.run(1), 1, 1) && core.registers().tcount == count &&
              completed(core.run(1), 1, 1) && core.registers().tcount == count - 1,
          "The absolute DM load altered the timer's two-clock enable timing");
    check(completed(core.run(1), 1, 1) && core.registers().mode2 == reserved &&
              core.registers().tcount == count - 2,
          "The absolute DM clear did not leave the retiring timer edge active");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == count - 2 &&
              !core.timer_expiry_in(),
          "The absolute DM clear did not take effect on the following edge");
    const auto stopped = core.state();
    const auto fault = core.run(1);
    check(fault.has_fault && fault.fault.address == stopped.registers.pc &&
              fault.fault.instruction == refused_control && fault.progress == sharc::Progress{} &&
              core.registers() == stopped.registers && core.state().progress == stopped.progress &&
              !core.timer_expiry_in(),
          "The absolute DM load changed another MODE2 control before refusing it");
    core.restore(pending);
    check(completed(core.run_until(stopped.progress.base_cycles), 4, 4) && core.state() == stopped,
          "Restoring the pending absolute DM timer update changed its deadline");
    core.restore(before);
    check(completed(core.run_until(stopped.progress.base_cycles), 5, 5) && core.state() == stopped,
          "Grouping the absolute DM timer updates changed clock or architectural state");
  }
}

enum class Mode2Address : std::uint8_t { absolute, preindexed, compact_preindexed };

void cache_mode_internal_dm(sharc::ExecutionMode mode, Mode2Address addressing) {
  constexpr std::uint32_t dm = 0x92000;
  constexpr std::uint32_t pm = 0x94000;
  constexpr std::uint32_t external = 0x200000;
  constexpr std::uint32_t modifier = 0xfffffffe;
  constexpr std::uint32_t displacement = 2;
  constexpr unsigned index_register = 1;
  constexpr unsigned modifier_register = 3;
  constexpr std::uint32_t isa = fixture::code_address;
  constexpr std::uint32_t visa = 0x120400;
  constexpr unsigned group_offset = 3;
  constexpr unsigned wide = 3;
  constexpr std::uint32_t ram_id = 47;
  constexpr auto cache_disable = 1U << 4;
  constexpr auto reserved = 0x42000000U;
  constexpr std::uint64_t absolute = 0x107400000000 | dm;
  constexpr std::uint64_t indexed = 0x42fe3a000000; // MODE2 = DM(M3,I1).
  const auto read_mode = addressing == Mode2Address::absolute ? absolute : indexed;
  constexpr std::uint64_t no_compute_marker = 0x3f0000;
  const bool compact = addressing == Mode2Address::compact_preindexed;
  const unsigned visa_load_width = compact ? 2U : wide;
  const auto visa_second_group = visa + visa_load_width + (2 * wide);
  constexpr std::uint64_t pm_read = 0x120000000000 | pm;
  const std::array words{read_mode, pm_read, nop, read_mode, nop, pm_read};
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) {
    if (compact && word == read_mode) {
      fixture::append(parcels, word | no_compute_marker, fixture::Width::wide_word);
    } else {
      fixture::append(parcels, word);
    }
  }
  fixture::add_visa_code(program, visa, parcels.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.insert(variant.entries.end(), {isa + group_offset, visa, visa_second_group});
  variant.layout.regions.push_back(fixture::normal_region(dm, 1, ram_id));
  auto external_dm = fixture::normal_region(external, 1, ram_id);
  external_dm.byte_offset = sizeof(std::uint32_t);
  variant.layout.regions.push_back(external_dm);
  auto cacheable = fixture::normal_region(pm, 1, fixture::Program::storage_id);
  cacheable.space = sharc::MemorySpace::program;
  cacheable.writable = false;
  variant.layout.regions.push_back(cacheable);
  const auto image = fixture::compile(program.code, mode);

  struct Entries {
    sharc::InstructionSet set;
    std::uint32_t first;
    unsigned load_width;
    std::uint32_t second;
  };

  const std::array entries{Entries{.set = sharc::InstructionSet::isa,
                                   .first = isa,
                                   .load_width = 1,
                                   .second = isa + group_offset},
                           Entries{.set = sharc::InstructionSet::visa,
                                   .first = visa,
                                   .load_width = visa_load_width,
                                   .second = visa_second_group}};
  for (const auto &[set, entry, width, second_group] :
       std::span(entries).subspan(compact ? 1U : 0U)) {
    for (const auto prior : {0U, cache_disable}) {
      std::array ram{prior ^ cache_disable, prior ^ cache_disable};
      sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(ram))), mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(entry, set);
      auto initial = core.registers();
      initial.mode2 = reserved | prior;
      initial.dag[0][index_register].index = dm + displacement;
      initial.dag[0][modifier_register].modifier = modifier;
      core.set_registers(initial);
      check(completed(core.run(1), 1, 1) && core.registers().mode2 == (reserved | ram[0]) &&
                core.registers().dag[0][index_register] == initial.dag[0][index_register],
            "The internal DM load did not change CADIS through its normal retirement");
      const auto pending = core.save();
      const auto before = core.state();
      for (unsigned replay = 0; replay < 2; ++replay) {
        const auto fault = core.run(1);
        check(fault.has_fault && fault.fault.address == entry + width &&
                  fault.fault.instruction == pm_read && fault.progress == sharc::Progress{} &&
                  core.state().progress == before.progress &&
                  core.registers() == before.registers && core.instruction_cache().known_empty,
              "An immediate PM follower escaped the CADIS effect boundary");
        core.restore(pending);
      }
      core.reset(second_group, set);
      initial = core.registers();
      initial.mode2 = reserved | prior;
      initial.dag[0][index_register].index = dm + displacement;
      initial.dag[0][modifier_register].modifier = modifier;
      core.set_registers(initial);
      check(completed(core.run(3), 3, 3) &&
                core.instruction_cache().known_empty == (ram[0] == cache_disable),
            "The internal DM load changed the first permitted cacheable read");
      if (addressing != Mode2Address::absolute) {
        core.reset(entry, set);
        initial = core.registers();
        initial.mode2 = reserved | prior;
        initial.dag[0][index_register].index = external + displacement;
        initial.dag[0][modifier_register].modifier = modifier;
        core.set_registers(initial);
        const auto state = core.state();
        const auto fault = core.run(1);
        check(fault.has_fault && fault.fault.reason == sharc::FaultReason::unsupported_feature &&
                  fault.fault.address == entry && fault.progress == sharc::Progress{} &&
                  core.registers() == state.registers && core.state().progress == state.progress,
              "The preindexed MODE2 load accepted an external DM address or changed state");
      }
    }
  }
}

void timer_mode_postmodified_dm(sharc::ExecutionMode mode) {
  constexpr std::uint64_t load = 0x52fe3a000000; // MODE2 = DM(I1,M3).
  constexpr std::uint64_t compact_load = load | 0x3f0000;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint32_t dm = 0x92000;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t compact = visa + 0x10;
  constexpr std::uint32_t ram_id = 47;
  constexpr auto timer_enable = 1U << 5;
  constexpr auto external_cache_disable = 1U << 6;
  constexpr auto count = 7U;
  constexpr unsigned index = 1;
  constexpr unsigned modifier = 3;
  constexpr std::uint32_t decrement = 0xfffffffe;
  const std::array words{load, nop, nop};
  fixture::Program program(words);
  sharc::CodeSpan full_visa;
  for (const auto word : words) { fixture::append(full_visa, word); }
  fixture::add_visa_code(program, visa, full_visa.parcels);
  sharc::CodeSpan compact_visa;
  fixture::append(compact_visa, compact_load, fixture::Width::wide_word);
  fixture::append(compact_visa, compact_nop, fixture::Width::short_word);
  fixture::append(compact_visa, compact_nop, fixture::Width::short_word);
  fixture::add_visa_code(program, compact, compact_visa.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.insert(variant.entries.end(), {visa, compact});
  variant.layout.regions.push_back(fixture::normal_region(dm, 3, ram_id));
  const auto image = fixture::compile(program.code, mode);
  const std::array entries{std::pair{fixture::code_address, sharc::InstructionSet::isa},
                           std::pair{visa, sharc::InstructionSet::visa},
                           std::pair{compact, sharc::InstructionSet::visa}};
  for (const auto &[entry, set] : entries) {
    std::array ram{0U, external_cache_disable, timer_enable};
    sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(ram))), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(entry, set);
    auto initial = core.registers();
    initial.tcount = count;
    initial.dag[0][index].index = dm + 2;
    initial.dag[0][modifier].modifier = decrement;
    core.set_registers(initial);
    check(completed(core.run(1), 1, 1) &&
              core.registers().mode2 == (initial.mode2 | timer_enable) &&
              core.registers().dag[0][index].index == dm && core.registers().tcount == count,
          "Postmodified MODE2 load did not read the old index before updating it");
    const auto pending = core.save();
    check(completed(core.run(2), 2, 2) && core.registers().tcount == count - 1,
          "Postmodified MODE2 load changed the timer enable deadline");
    const auto enabled = core.state();
    core.restore(pending);
    check(completed(core.run(2), 2, 2) && core.state() == enabled,
          "Postmodified MODE2 load changed the pending timer state on replay");

    core.reset(entry, set);
    initial = core.registers();
    initial.dag[0][index].index = dm + 1;
    initial.dag[0][modifier].modifier = decrement;
    core.set_registers(initial);
    const auto before = core.state();
    const auto fault = core.run(1);
    check(fault.has_fault && fault.fault.reason == sharc::FaultReason::unsupported_feature &&
              fault.fault.address == entry && fault.progress == sharc::Progress{} &&
              core.registers() == before.registers && core.state().progress == before.progress,
          "Refused postmodified MODE2 load changed the index, control state or timing");
  }
}

void timer_mode_predicated_dm(sharc::ExecutionMode mode, bool postmodified) {
  constexpr std::uint64_t preindexed_load = 0x42c03a000000;   // IF EQ MODE2 = DM(M3,I1).
  constexpr std::uint64_t postmodified_load = 0x52c03a000000; // IF EQ MODE2 = DM(I1,M3).
  const auto load = postmodified ? postmodified_load : preindexed_load;
  const auto compact_load = load | 0x3f0000;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint32_t dm = 0x92000;
  constexpr std::uint32_t external = 0x200000;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t compact = visa + 0x10;
  constexpr unsigned ram_id = 47;
  constexpr unsigned io_id = 48;
  constexpr unsigned index = 1;
  constexpr unsigned modifier = 3;
  constexpr unsigned displacement = 2;
  constexpr std::uint32_t decrement = 0xfffffffe;
  const auto address_offset = postmodified ? 0U : displacement;
  const auto index_change = postmodified ? displacement : 0U;
  constexpr auto simd = 1U << 21;
  constexpr auto equal = 1U;
  constexpr auto timer_enable = 1U << 5;
  constexpr auto count = 9U;
  const std::array words{load, nop, nop};
  fixture::Program program(words);
  sharc::CodeSpan full_visa;
  for (const auto word : words) { fixture::append(full_visa, word); }
  fixture::add_visa_code(program, visa, full_visa.parcels);
  sharc::CodeSpan compact_visa;
  fixture::append(compact_visa, compact_load, fixture::Width::wide_word);
  fixture::append(compact_visa, compact_nop, fixture::Width::short_word);
  fixture::append(compact_visa, compact_nop, fixture::Width::short_word);
  fixture::add_visa_code(program, compact, compact_visa.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.insert(variant.entries.end(), {visa, compact});
  variant.layout.regions.push_back(fixture::normal_region(dm, 1, ram_id));
  variant.layout.regions.push_back(
      {.first = external, .count = 1, .storage_id = io_id, .byte_stride = sizeof(std::uint32_t)});
  const auto image = fixture::compile(program.code, mode);
  constexpr std::array entries{std::pair{fixture::code_address, sharc::InstructionSet::isa},
                               std::pair{visa, sharc::InstructionSet::visa},
                               std::pair{compact, sharc::InstructionSet::visa}};
  for (const auto &[entry, set] : entries) {
    std::array ram{timer_enable};
    auto memory = program.memory(ram_id, std::as_writable_bytes(std::span(ram)));
    bool called{};
    memory.io = {.owner = &called,
                 .read = [](void *owner,
                            sharc::MemorySpace,
                            sharc::MemoryView,
                            std::uint32_t,
                            std::uint64_t &value) noexcept {
                   *static_cast<bool *>(owner) = true;
                   value = timer_enable;
                   return true;
                 }};
    sharc::Core core(memory, mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(entry, set);
    auto initial = core.registers();
    initial.mode1 = simd;
    initial.tcount = count;
    initial.dag[0][index].index = external + address_offset;
    initial.dag[0][modifier].modifier = decrement;
    core.set_registers(initial);
    check(completed(core.run(3), 3, 3) && core.registers().mode2 == initial.mode2 &&
              core.registers().tcount == count &&
              core.registers().dag[0][index] == initial.dag[0][index] && !called,
          "A false predicate read the external source, modified the index, or changed MODE2");
    core.reset(entry, set);
    initial.pe[1].astat = equal;
    core.set_registers(initial);
    check(completed(core.run(3), 3, 3) && core.registers().mode2 == initial.mode2 &&
              core.registers().tcount == count &&
              core.registers().dag[0][index].index == external + address_offset - index_change &&
              !called,
          "A PEy-only predicate did not preserve the scalar load and postmodification rules");
    core.reset(entry, set);
    initial.pe[0].astat = equal;
    initial.pe[1].astat = 0;
    core.set_registers(initial);
    const auto before = core.state();
    const auto refused = core.run(1);
    check(refused.has_fault && refused.fault.reason == sharc::FaultReason::unsupported_feature &&
              refused.fault.address == entry && refused.progress == sharc::Progress{} &&
              core.registers() == before.registers && core.state().progress == before.progress &&
              !called,
          "The selected external MODE2 load invoked a callback or changed state");
    core.reset(entry, set);
    initial.dag[0][index].index = dm + address_offset;
    core.set_registers(initial);
    check(completed(core.run(3), 3, 3) &&
              core.registers().mode2 == (initial.mode2 | timer_enable) &&
              core.registers().tcount == count - 1 &&
              core.registers().dag[0][index].index == dm + address_offset - index_change && !called,
          "The selected internal MODE2 load missed the TIMEN edge or the addressing rule");
  }
}

void timer_mode_callback_refusal(sharc::ExecutionMode mode) {
  constexpr auto entry = fixture::code_address;
  constexpr std::uint32_t address = 0x92000;
  constexpr std::uint32_t io_id = 47;
  constexpr std::uint64_t word = 0x107400000000 | address;
  constexpr auto enable_timer = 1U << 5;
  fixture::Program program(std::array{word, nop});
  program.code.variants.front().layout.regions.push_back(
      {.first = address, .count = 1, .storage_id = io_id, .byte_stride = sizeof(std::uint32_t)});
  auto memory = program.memory();
  bool called{};
  memory.io = {.owner = &called,
               .read = [](void *owner,
                          sharc::MemorySpace,
                          sharc::MemoryView,
                          std::uint32_t,
                          std::uint64_t &value) noexcept {
                 *static_cast<bool *>(owner) = true;
                 value = enable_timer;
                 return true;
               }};
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(memory, mode);
  core.reset(entry);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  const auto before = core.state();
  const auto stopped = core.run(1);
  check(stopped.has_fault && stopped.fault.address == entry && stopped.fault.instruction == word &&
            stopped.progress == sharc::Progress{} && core.registers() == before.registers &&
            core.state().progress == before.progress && !called,
        "An unbacked DM timer load invoked an owner callback before refusing the packet");
}

void compact_cache_timer_modes(sharc::ExecutionMode mode) {
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t cache_disable = 1U << 4;
  constexpr std::uint32_t timer_enable = 1U << 5;
  constexpr std::uint32_t condition_equal = 1U;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t count = 8;
  constexpr unsigned full_bits = 48;
  constexpr std::uint32_t pm_address = 0x94000;
  constexpr std::uint64_t pm_load = 0x120000000000 | pm_address;
  constexpr std::array<std::uint16_t, 8> parcels{0x0ff4,
                                                 0x0030, // MODE2 = CADIS | TIMEN (32-bit Type 17b).
                                                 0x0001, // 16-bit NOP.
                                                 0x7001,
                                                 0x3a3f, // IF EQ MODE2 = R2 (32-bit Type 5b).
                                                 0x1200,
                                                 0x0009,
                                                 0x4000};
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa, parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa);
  variant.layout.regions.push_back({.space = sharc::MemorySpace::program,
                                    .first = pm_address,
                                    .count = 2,
                                    .storage_id = fixture::Program::storage_id,
                                    .byte_stride = fixture::Program::word_bytes,
                                    .writable = false,
                                    .initialized = true});
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(visa, sharc::InstructionSet::visa);
  auto initial = core.registers();
  initial.mode1 = simd;
  initial.pe[1].astat = condition_equal;
  initial.tcount = count;
  core.set_registers(initial);
  const auto enabled = initial.mode2 | cache_disable | timer_enable;
  check(completed(core.run(2), 2, 2) && core.registers().pc == visa + 3 &&
            core.registers().mode2 == enabled && core.registers().tcount == count,
        "Compact MODE2 immediate did not publish both controls over mixed instruction widths");
  const auto before = core.save();
  check(completed(core.run(2), 2, 2) && core.registers().pc == visa + 8 &&
            core.registers().mode2 == enabled && core.registers().tcount == count - 2 &&
            core.instruction_cache().known_empty,
        "A PEy-only compact MODE2 move changed CADIS, TIMEN or the following PM read");
  core.restore(before);
  auto selected = core.registers();
  selected.pe[0].astat = condition_equal;
  selected.pe[0].data[0][2] = 0;
  core.set_registers(selected);
  check(completed(core.run(1), 1, 1) && core.registers().pc == visa + 5 &&
            core.registers().mode2 == initial.mode2 && core.registers().tcount == count - 1,
        "The selected compact MODE2 transfer failed to clear CADIS and TIMEN at issue");
  const auto pending = core.save();
  for (unsigned replay = 0; replay < 2; ++replay) {
    const auto stopped = core.run(1);
    check(stopped.has_fault && stopped.fault.address == visa + 5 &&
              stopped.fault.instruction_bits == full_bits && stopped.fault.instruction == pm_load &&
              stopped.progress == sharc::Progress{} && core.instruction_cache().known_empty,
          "The compact MODE2 transfer did not keep its refused PM follower across replay");
    core.restore(pending);
  }
}

struct ParallelTimerTransfer {
  static constexpr auto timer_enable = 1U << 5;
  static constexpr auto external_cache_disable = 1U << 6;
  static constexpr auto simd = 1U << 21;
  static constexpr auto az = 1U;
  static constexpr auto reserved = 0x42000000U;
  static constexpr auto initial_count = 7U;
  static constexpr unsigned int result_register = 6;
  static constexpr std::uint64_t result_seed = 0x123456789a;
  static constexpr std::uint64_t one = 1U << 8;
  static constexpr std::uint64_t compute_field = 0x7fffff;
};

struct Mode2Alu {
  std::uint64_t field;
  std::array<std::uint64_t, 2> left, right, result;
  std::array<std::uint32_t, 2> status;
};

constexpr auto integer_unit = ParallelTimerTransfer::one;
constexpr std::uint32_t floating_status = 1U << 10;
constexpr std::uint32_t negative_status = 1U << 2; // ASTAT.AN, PRM Table A-6.
constexpr std::uint32_t newest_compare = 1U << 31;
constexpr auto seed = ParallelTimerTransfer::result_seed;
constexpr std::array<std::uint64_t, 2> floating_left{0x3fc0000000, 0x4060000000};  // 1.5, 3.5.
constexpr std::array<std::uint64_t, 2> floating_right{0xc060000000, 0x4090000000}; // -3.5, 4.5.
constexpr std::array mode2_alu_cases{
    Mode2Alu{.field = fixture::add(6, 0, 1) & ParallelTimerTransfer::compute_field,
             .left = {2 * integer_unit, 3 * integer_unit},
             .right = {4 * integer_unit, 5 * integer_unit},
             .result = {6 * integer_unit, 8 * integer_unit},
             .status = {0, 0}},
    Mode2Alu{.field = 0x081601, // F6 = F0 + F1.
             .left = floating_left,
             .right = floating_right,
             .result = {0xc000000000, 0x4100000000}, // -2, 8.
             .status = {floating_status | negative_status, floating_status}},
    Mode2Alu{.field = 0x082601, // F6 = F0 - F1.
             .left = floating_left,
             .right = floating_right,
             .result = {0x40a0000000, 0xbf80000000}, // 5, -1.
             .status = {floating_status, floating_status | negative_status}},
    Mode2Alu{.field = 0x08a001, // COMP(F0,F1).
             .left = floating_left,
             .right = floating_right,
             .result = {seed, seed},
             .status = {floating_status | newest_compare, floating_status | negative_status}},
    Mode2Alu{.field = 0x0bd601, // F6 = SCALB F0 BY R1.
             .left = floating_left,
             .right = {integer_unit, 0xffffffff00},  // 1, -1.
             .result = {0x4040000000, 0x3fe0000000}, // 3, 1.75.
             .status = {floating_status, floating_status}},
    Mode2Alu{.field = 0x0ca600,                        // F6 = FLOAT R0.
             .left = {3 * integer_unit, 0xfffffffb00}, // 3, -5.
             .right = {0, 0},
             .result = {0x4040000000, 0xc0a0000000}, // 3, -5.
             .status = {floating_status, floating_status | negative_status}},
};

void check_parallel_timer_transfer(sharc::Core &core, const Mode2Alu &alu, std::uint64_t packet) {
  using Case = ParallelTimerTransfer;
  auto initial = core.registers();
  initial.mode1 = Case::simd;
  initial.mode2 = Case::reserved;
  initial.tcount = Case::initial_count;
  initial.pe[1].astat = Case::az;
  for (unsigned lane = 0; lane < initial.pe.size(); ++lane) {
    auto &pe = initial.pe[lane];
    pe.data[0][0] = alu.left[lane];
    pe.data[0][1] = alu.right[lane];
    pe.data[0][2] = Case::timer_enable * Case::one;
    pe.data[0][Case::result_register] = Case::result_seed;
  }
  core.set_registers(initial);
  check(completed(core.run(1), 1, 1) && core.registers().mode2 == Case::reserved &&
            core.registers().tcount == Case::initial_count && !core.timer_expiry_in() &&
            core.registers().pe[0].data[0][Case::result_register] == Case::result_seed &&
            core.registers().pe[1].data[0][Case::result_register] == alu.result[1] &&
            core.registers().pe[1].astat == alu.status[1],
        "PEy compute changed TIMEN or lost the first selected result");

  auto selected = core.registers();
  selected.pe[0].astat = Case::az;
  core.set_registers(selected);
  const auto before = core.save();
  check(completed(core.run(1), 1, 1) &&
            core.registers().mode2 == (Case::reserved | Case::timer_enable) &&
            core.registers().tcount == Case::initial_count &&
            core.registers().pe[0].data[0][Case::result_register] == alu.result[0] &&
            core.registers().pe[0].astat == alu.status[0] &&
            core.registers().pe[1].data[0][Case::result_register] == alu.result[1] &&
            core.registers().pe[1].astat == alu.status[1],
        "PEx compute or TIMEN moved to a different instruction boundary");
  const auto pending = core.save();
  check(completed(core.run(1), 1, 1) && core.registers().tcount == Case::initial_count &&
            completed(core.run(1), 1, 1) && core.registers().tcount == Case::initial_count - 1,
        "A parallel ALU operation changed the two-clock timer enable latency");
  const auto started = core.state();
  core.restore(pending);
  check(completed(core.run(2), 2, 2) && core.state() == started,
        "A pending parallel TIMEN write changed on snapshot replay");
  core.restore(before);
  check(completed(core.run(3), 3, 3) && core.state() == started,
        "Grouping a parallel TIMEN write changed the timer or arithmetic results");

  auto invalid = core.registers();
  invalid.pe[0].astat = invalid.pe[1].astat = Case::az;
  invalid.pe[0].data[0][2] = Case::external_cache_disable * Case::one;
  invalid.pe[0].data[0][0] = Case::one;
  core.set_registers(invalid);
  const auto stopped = core.state();
  const auto result = core.run(1);
  check(result.has_fault && result.fault.address == stopped.registers.pc &&
            result.fault.instruction == packet && result.progress == sharc::Progress{} &&
            core.registers() == stopped.registers && core.state().progress == stopped.progress,
        "An unsupported MODE2 change published a timer or parallel arithmetic effect");
}

void parallel_timer_transfer(sharc::ExecutionMode mode, const Mode2Alu &alu) {
  const std::uint64_t packet = 0x70013a000000 | alu.field; // IF EQ MODE2 = R2, compute.
  const std::array words{packet, packet, nop, nop, packet};
  constexpr std::uint32_t visa = 0x120400;
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  program.code.variants.front().entries.push_back(visa);
  const auto native = fixture::compile(program.code, mode);
  for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(entry, set);
    check_parallel_timer_transfer(core, alu, packet);
  }
}

struct IndexedTimerTransfer {
  static constexpr std::uint32_t address = 0x92000;
  static constexpr unsigned index = 1;
  static constexpr unsigned modifier = 3;
  static constexpr unsigned displacement = 2;
  static constexpr std::uint32_t decrement = 0U - displacement;
};

void check_parallel_indexed_timer_load(sharc::Core &core,
                                       std::uint32_t &word,
                                       bool postmodified,
                                       const Mode2Alu &alu) {
  using Timer = ParallelTimerTransfer;
  using Indexed = IndexedTimerTransfer;
  auto initial = core.registers();
  initial.mode1 = Timer::simd;
  initial.mode2 = Timer::reserved;
  initial.tcount = Timer::initial_count;
  auto &dag = initial.dag[0];
  dag[Indexed::index].index = Indexed::address + (postmodified ? 0 : Indexed::displacement);
  dag[Indexed::modifier].modifier = Indexed::decrement;
  const auto next_index =
      postmodified ? Indexed::address - Indexed::displacement : dag[Indexed::index].index;
  const auto index_value = [&] { return core.registers().dag[0][Indexed::index].index; };
  for (unsigned lane = 0; lane < initial.pe.size(); ++lane) {
    initial.pe[lane].data[0][0] = alu.left[lane];
    initial.pe[lane].data[0][1] = alu.right[lane];
    initial.pe[lane].data[0][Timer::result_register] = Timer::result_seed;
  }
  constexpr auto result_register = Timer::result_register;
  initial.pe[1].astat = Timer::az;
  core.set_registers(initial);
  const auto before = core.save();
  word = Timer::external_cache_disable;
  check(completed(core.run(1), 1, 1) && core.registers().mode2 == Timer::reserved &&
            core.registers().pe[0].data[0][result_register] == Timer::result_seed &&
            core.registers().pe[1].data[0][result_register] == alu.result[1] &&
            core.registers().pe[1].astat == alu.status[1] && index_value() == next_index,
        "PEy has a separate compute predicate and cannot load the shared MODE2");

  core.restore(before);
  initial.pe[0].astat = Timer::az;
  initial.pe[1].astat = 0;
  core.set_registers(initial);
  const auto rejected = core.save();
  const auto refusal = core.run(1);
  check(refusal.has_fault && refusal.fault.reason == sharc::FaultReason::unsupported_feature &&
            refusal.fault.address == initial.pc && refusal.progress == sharc::Progress{} &&
            core.registers() == initial && core.state().progress == sharc::Progress{},
        "An unsupported loaded MODE2 bit must refuse before arithmetic and DAG writeback");

  core.restore(rejected);
  word = Timer::timer_enable;
  check(completed(core.run(1), 1, 1) &&
            core.registers().mode2 == (Timer::reserved | Timer::timer_enable) &&
            core.registers().tcount == Timer::initial_count &&
            core.registers().pe[0].data[0][result_register] == alu.result[0] &&
            core.registers().pe[0].astat == alu.status[0] &&
            core.registers().pe[1].data[0][result_register] == Timer::result_seed &&
            index_value() == next_index,
        "PEx failed to commit the selected ALU, SRAM and DAG effects together");
  const auto pending = core.save();
  check(completed(core.run(1), 1, 1) && core.registers().tcount == Timer::initial_count &&
            completed(core.run(1), 1, 1) && core.registers().tcount == Timer::initial_count - 1,
        "Parallel indexed MODE2 load must retain the programmed TIMEN latency");
  const auto started = core.state();
  core.restore(pending);
  check(completed(core.run(2), 2, 2) && core.state() == started,
        "Saved parallel indexed MODE2 load lost its pending TIMEN transition");
}

void parallel_indexed_timer_load(sharc::ExecutionMode mode,
                                 bool postmodified,
                                 const Mode2Alu &alu) {
  using Indexed = IndexedTimerTransfer;
  // IF EQ compute, MODE2 = DM(M3,I1) or DM(I1,M3).
  constexpr std::uint64_t preindexed = 0x42c03a000000;
  constexpr std::uint64_t postindexed = 0x52c03a000000;
  const auto packet = (postmodified ? postindexed : preindexed) | alu.field;
  constexpr std::uint32_t visa = 0x120400;
  constexpr unsigned ram_id = 47;
  const std::array words{packet, nop, nop};
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa);
  variant.layout.regions.push_back(fixture::normal_region(Indexed::address, 1, ram_id));
  const auto image = fixture::compile(program.code, mode);
  for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    std::array<std::uint32_t, 1> ram{};
    sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(ram))), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(entry, set);
    check_parallel_indexed_timer_load(core, ram.front(), postmodified, alu);
  }
}

void immediate_offset_timer_load(sharc::ExecutionMode mode) {
  using Timer = ParallelTimerTransfer;
  using Indexed = IndexedTimerTransfer;
  constexpr std::uint64_t full_load = 0xa274fffffffe; // MODE2 = DM(-2,I1).
  constexpr std::uint64_t short_load = 0x92083a7e0000;
  constexpr std::uint64_t short_nop = 0x000100000000;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t compact = 0x120410;
  constexpr std::uint32_t external = 0x200000;
  constexpr unsigned ram_id = 47;
  const std::array words{full_load, nop, nop};
  fixture::Program program(words);
  sharc::CodeSpan full_parcels;
  for (const auto word : words) { fixture::append(full_parcels, word); }
  fixture::add_visa_code(program, visa, full_parcels.parcels);
  sharc::CodeSpan short_parcels;
  fixture::append(short_parcels, short_load, fixture::Width::wide_word);
  fixture::append(short_parcels, short_nop, fixture::Width::short_word);
  fixture::append(short_parcels, nop);
  fixture::add_visa_code(program, compact, short_parcels.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.insert(variant.entries.end(), {visa, compact});
  variant.layout.regions.push_back(fixture::normal_region(Indexed::address, 2, ram_id));
  variant.layout.regions.push_back(fixture::normal_region(external, 1, ram_id));
  const auto image = fixture::compile(program.code, mode);

  struct Entry {
    sharc::InstructionSet set;
    std::uint32_t pc;
    unsigned width;
  };

  constexpr auto entries =
      std::array{Entry{.set = sharc::InstructionSet::isa, .pc = fixture::code_address, .width = 1},
                 Entry{.set = sharc::InstructionSet::visa, .pc = visa, .width = 3},
                 Entry{.set = sharc::InstructionSet::visa, .pc = compact, .width = 2}};
  for (const auto [set, entry, width] : entries) {
    for (const auto context : {0U, Timer::simd}) {
      std::array words_in_ram{Timer::timer_enable, Timer::external_cache_disable};
      sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(words_in_ram))),
                       mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(entry, set);
      auto initial = core.registers();
      initial.mode1 = context;
      initial.mode2 = Timer::reserved;
      initial.tcount = Timer::initial_count;
      initial.dag[0][Indexed::index].index = Indexed::address + Indexed::displacement;
      core.set_registers(initial);
      check(completed(core.run(1), 1, 1) && core.registers().pc == entry + width &&
                core.registers().mode2 == (Timer::reserved | Timer::timer_enable) &&
                core.registers().dag[0][Indexed::index] == initial.dag[0][Indexed::index] &&
                core.registers().tcount == Timer::initial_count,
            "The immediate-offset MODE2 load read the wrong lane, shifted the index or ran early");
      const auto pending = core.save();
      check(completed(core.run(1), 1, 1) && core.registers().tcount == Timer::initial_count &&
                completed(core.run(1), 1, 1) && core.registers().tcount == Timer::initial_count - 1,
            "The immediate-offset load changed the two-clock TIMEN transition");
      const auto started = core.state();
      core.restore(pending);
      check(completed(core.run(2), 2, 2) && core.state() == started,
            "Immediate-offset MODE2 replay lost its clock or architectural state");

      core.reset(entry, set);
      initial.dag[0][Indexed::index].index = external + Indexed::displacement;
      core.set_registers(initial);
      const auto before = core.state();
      const auto fault = core.run(1);
      check(
          fault.has_fault && fault.fault.reason == sharc::FaultReason::unsupported_feature &&
              fault.fault.address == entry && fault.progress == sharc::Progress{} &&
              core.registers() == before.registers && core.state().progress == before.progress,
          "An immediate-offset MODE2 load accepted external backing or committed a partial effect");
    }
  }
}

void idle_interrupts(sharc::ExecutionMode mode) {
  constexpr unsigned period = 29;
  constexpr unsigned first_count = 7;
  constexpr std::array words{fixture::immediate(period_register, period),
                             fixture::immediate(count_register, first_count),
                             enable,
                             nop,
                             idle,
                             nop};
  fixture::Program program(words);
  program.add_span(high.vector, std::array{rti});
  program.add_span(low.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {high, low};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable;
  initial.imask |= high_mask | low_mask;
  core.set_registers(initial);

  const auto slept = core.run(16);
  check(completed(slept, 5, 5) && slept.execution == sharc::ExecutionState::sleeping &&
            core.timer_expiry_in() == first_count - 1,
        "IDLE did not retain an active timer after retirement");
  const auto sleeping = core.save();
  const auto idle_progress = core.state().progress;
  core.clock_core_timer(first_count - 2);
  check(core.timer_expiry_in() == 1 && !core.interrupt_latched(high.source) &&
            core.state().progress == idle_progress,
        "Owner idle clocks changed nominal progress or expired the timer early");
  core.clock_core_timer(1);
  check(core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            core.interrupt_ready(high),
        "Timer expiry did not make its high-priority vector available from IDLE");
  core.interrupt(high);
  check(!core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            !core.interrupt_ready(low) && core.registers().tcount == period - 3,
        "High-priority entry lost the low latch or the timer's refill clocks");
  check(completed(core.run(1), 1, 4) && core.interrupt_ready(low),
        "High-priority RTI did not restore the interrupted continuation and low eligibility");
  core.interrupt(low);
  check(completed(core.run(1), 1, 4) && core.registers().irptl == 0 && core.registers().imaskp == 0,
        "Low-priority RTI did not clear the remaining timer event");
  core.restore(sleeping);
  core.clock_core_timer(first_count - 1);
  check(core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            core.state().progress == idle_progress,
        "Clocking a restored IDLE image did not reproduce both expiry latches");
}

void refuse_delayed_timer_exit(sharc::ExecutionMode mode) {
  constexpr auto entry = fixture::code_address;
  constexpr auto timer_enable = 1U << 5;
  constexpr auto period = 29U;
  constexpr std::uint64_t rti_db = 0x0b3e04000000;
  constexpr std::uint64_t jump_ci_db = 0x063e05000000 | (entry + 1);
  const std::array words{idle, nop};
  fixture::Program program(words);
  program.add_span(high.vector, std::array{rti_db, nop, nop});
  program.add_span(low.vector, std::array{jump_ci_db, nop, nop});
  program.code.variants.front().interrupt_vectors = {high, low};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  for (const auto request : {high, low}) {
    core.reset(entry);
    auto initial = core.registers();
    initial.mode1 = interrupt_enable;
    initial.mode2 = timer_enable;
    initial.imask = request.source == high.source ? high_mask : low_mask;
    initial.tcount = 1;
    initial.tperiod = period;
    core.set_registers(initial);
    check(completed(core.run(1), 1, 1) && core.interrupt_ready(request),
          "Timer did not request the selected vector after IDLE");
    core.interrupt(request);
    const auto before = core.registers();
    const auto pulse = core.timer_output_clocks();
    const auto executed = core.state().progress;
    const auto encoded = request.source == high.source ? rti_db : jump_ci_db;
    check(before.status_depth == 1 && before.pc_stack_pointer == 1 && pulse,
          "Timer interrupt did not push its status and PC with an active pulse");
    const auto saved = core.save();
    for (const auto limit : {1U, 3U}) {
      const auto result = core.run(limit);
      check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
                result.fault.address == request.vector && result.fault.instruction == encoded &&
                result.progress == sharc::Progress{} && core.state().progress == executed &&
                core.registers() == before && core.timer_output_clocks() == pulse,
            "Delayed timer exit advanced state before refusing the silicon anomaly");
      core.restore(saved);
    }
  }
}

void bulk_output_pulse(sharc::ExecutionMode mode) {
  constexpr auto start_count = 3U;
  constexpr auto period = 11U;
  constexpr auto repetition = 1'000U;
  constexpr auto since_expiry = 5U;
  constexpr auto pulse_width = 8U;
  constexpr auto timer_enable = 1U << 5;
  constexpr std::array words{idle, nop};
  fixture::Program program(words);
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  check(completed(core.run(1), 1, 1), "The pulse fixture did not enter IDLE");
  auto initial = core.registers();
  initial.mode2 |= timer_enable;
  initial.tperiod = period;
  initial.tcount = start_count;
  core.set_registers(initial);

  constexpr auto repeated_clocks = (period + 1) * repetition;
  core.clock_core_timer(start_count + repeated_clocks + since_expiry);
  check(core.timer_output_clocks() == pulse_width - since_expiry &&
            core.registers().tcount == period - (since_expiry - 1),
        "A bulk interval did not leave the output at the most recent expiry phase");
  const auto pulse = core.save();
  auto stopped = core.registers();
  stopped.mode2 &= ~timer_enable;
  core.set_registers(stopped);
  core.clock_core_timer(pulse_width - since_expiry - 1);
  check(core.timer_output_clocks() == 1 && core.registers().tcount == stopped.tcount,
        "Disabled timer lost a pending output pulse or still decremented");
  core.clock_core_timer(1);
  check(!core.timer_output_clocks() && core.registers().tcount == stopped.tcount,
        "Disabled timer output did not fall on the nominal pulse boundary");

  core.restore(pulse);
  core.clock_core_timer(pulse_width - since_expiry);
  check(!core.timer_output_clocks() && core.registers().tcount == period - (pulse_width - 1),
        "A restored pulse did not reproduce its output level and countdown");
}

void delayed_timer_interrupt(sharc::ExecutionMode mode) {
  constexpr auto target = fixture::code_address + 4;
  constexpr std::uint64_t jump = 0x063e04000000 | target; // JUMP target (DB).
  constexpr std::array words{jump, nop, nop, nop, nop};
  constexpr std::uint32_t timer_enable = 1U << 5;
  constexpr auto longest_period = std::numeric_limits<std::uint32_t>::max();
  fixture::Program program(words);
  program.add_span(high.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {high};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable;
  initial.mode2 |= timer_enable;
  initial.imask |= high_mask;
  initial.tcount = 1;
  initial.tperiod = longest_period;
  core.set_registers(initial);
  const auto expiry = core.run(16);
  check(completed(expiry, 1, 1) && expiry.execution == sharc::ExecutionState::yielded &&
            core.interrupt_latched(high.source) && !core.interrupt_ready(high),
        "Timer expiry did not preserve the first delayed branch boundary");
  const auto pending = core.save();
  const auto delayed = core.run(16);
  check(delayed.progress.instructions == 2 && !delayed.has_fault &&
            delayed.execution == sharc::ExecutionState::yielded && core.registers().pc == target &&
            core.interrupt_ready(high),
        "Pending timer interrupt crossed an eligible delayed redirect without an owner return");

  core.restore(pending);
  constexpr auto full_period = std::uint64_t{longest_period} + 1;
  check(core.timer_expiry_in() == full_period,
        "Maximum TPERIOD did not yield a full 32-bit interval plus reload");
  core.clock_core_timer(full_period - 1);
  check(core.registers().tcount == 1 && core.timer_expiry_in() == 1,
        "Bulk timer clocks wrapped before the maximum period expired");
  core.clock_core_timer(1);
  check(core.registers().tcount == 0 && core.timer_expiry_in() == full_period,
        "Bulk timer clocks missed the maximum-period expiry");
}
}

int main() {
  return fixture::run_test([] {
    for (const auto mode : fixture::numeric_modes) {
      immediate_offset_timer_load(mode);
      for (const auto &alu : mode2_alu_cases) {
        parallel_indexed_timer_load(mode, false, alu);
        parallel_indexed_timer_load(mode, true, alu);
        parallel_timer_transfer(mode, alu);
      }
      programmed_timer(mode);
      timer_mode_transfers(mode);
      timer_mode_internal_dm(mode);
      cache_mode_internal_dm(mode, Mode2Address::absolute);
      cache_mode_internal_dm(mode, Mode2Address::preindexed);
      cache_mode_internal_dm(mode, Mode2Address::compact_preindexed);
      timer_mode_postmodified_dm(mode);
      timer_mode_predicated_dm(mode, false);
      timer_mode_predicated_dm(mode, true);
      timer_mode_callback_refusal(mode);
      compact_cache_timer_modes(mode);
      idle_interrupts(mode);
      refuse_delayed_timer_exit(mode);
      delayed_timer_interrupt(mode);
      bulk_output_pulse(mode);
    }
  });
}
