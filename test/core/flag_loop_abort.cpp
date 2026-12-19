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
using sharc::InstructionSet;

constexpr auto classic_entry = fixture::code_address;
constexpr std::uint32_t visa_entry = 0x120d00;
constexpr std::uint32_t full_parcels = 3;
constexpr std::uint32_t tail_count = 6;
constexpr std::uint32_t delayed_tail_count = 8;
constexpr std::uint32_t loop_count = 2;
constexpr std::uint32_t flag1_sample = 1U << 2;
constexpr std::uint32_t flag1_direction = 1U << 3;
constexpr std::uint32_t dag_index = 8;
constexpr std::uint32_t dag_offset = 2;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint64_t one = 1U << 8;

enum class Branch : std::uint8_t { direct, indirect, wide_indirect };

struct Form {
  InstructionSet encoding;
  Branch branch;
  bool inverted;
  bool delayed{};
  bool forever{};

  [[nodiscard]] bool visa() const { return encoding == InstructionSet::visa; }

  [[nodiscard]] std::uint32_t entry() const { return visa() ? visa_entry : classic_entry; }

  [[nodiscard]] std::uint32_t full() const { return visa() ? full_parcels : 1; }

  [[nodiscard]] std::uint32_t site() const { return entry() + full() + 1; }

  [[nodiscard]] std::uint32_t branch_width() const {
    return branch == Branch::wide_indirect ? 2U : full();
  }

  [[nodiscard]] std::uint32_t following() const { return site() + branch_width(); }

  [[nodiscard]] std::uint32_t tail() const { return delayed ? delayed_tail_count : tail_count; }

  [[nodiscard]] std::uint32_t end() const {
    return following() + (delayed ? 1U : full()) + ((tail() - 2) * full());
  }

  [[nodiscard]] std::uint32_t after_slots() const { return following() + 1 + full(); }

  [[nodiscard]] std::uint32_t target() const { return end() + full(); }
};

std::uint64_t abort_word(const Form &form) {
  constexpr std::uint64_t la = 1ULL << 38;
  constexpr std::uint64_t complement = 1ULL << 37;
  constexpr std::uint64_t flag1 = 0x001400000000;
  constexpr std::uint64_t direct = 0x060000000000;
  constexpr std::uint64_t dag = 0x080000000000;
  constexpr std::uint64_t optional_compute_mask = 0x7fffff;
  constexpr std::uint64_t omit_compute = 0x0000003f0000;
  constexpr std::uint64_t db = 1ULL << 26;
  const auto condition = la | flag1 | (form.inverted ? complement : 0) | (form.delayed ? db : 0);
  if (form.branch == Branch::direct) { return direct | condition | form.target(); }
  const auto compute = form.branch == Branch::wide_indirect
                           ? omit_compute
                           : fixture::add(0, 1, 1) & optional_compute_mask;
  return dag | condition | compute;
}

fixture::Program program_for(const Form &form) {
  constexpr std::uint64_t do_count = 0x0c0000000000ULL | (std::uint64_t{loop_count} << 24U);
  constexpr std::uint64_t classic_nop = 0;
  constexpr std::uint64_t compact_visa_nop = 1ULL << 32;
  constexpr auto do_forever = 0x0e3e00000000ULL;
  const auto setup = (form.forever ? do_forever : do_count) | (form.end() - form.entry());
  const auto abort = abort_word(form);
  std::array<std::uint64_t, tail_count + 4> classic{setup, classic_nop, abort};
  if (form.visa()) { classic.fill(classic_nop); }
  fixture::Program program(classic);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(form.entry() == classic_entry ? form.site() : form.entry());
  variant.entries.push_back(form.target());
  variant.owner_boundaries.push_back(form.site());
  if (form.visa()) {
    variant.entries.push_back(form.site());
    sharc::CodeSpan body;
    fixture::append(body, setup);
    fixture::append(body, compact_visa_nop, fixture::Width::short_word);
    const auto width = form.branch == Branch::wide_indirect ? fixture::Width::wide_word
                                                            : fixture::Width::full_word;
    fixture::append(body, abort, width);
    if (form.delayed) {
      fixture::append(body, compact_visa_nop, fixture::Width::short_word);
      fixture::append(body, fixture::add(2, 2, 1));
    }
    const auto padding = form.tail() + 1 - (form.delayed ? 2U : 0U);
    for (unsigned index = 0; index < padding; ++index) { fixture::append(body, classic_nop); }
    fixture::add_visa_code(program, visa_entry, body.parcels);
  }
  return program;
}

void sample_pin(sharc::Core &core, const Form &form, bool taken) {
  auto registers = core.registers();
  // Drive the inverse of the pin sample so using the output latch in place of
  // the owner sample changes the result in every case.
  const bool high = taken != form.inverted;
  registers.flags = flag1_direction | (high ? flag1_sample : 0U);
  registers.flag_latches = high ? 0U : flag1_sample;
  core.set_registers(registers);
}

void check_boundary(const sharc::Core &core, const Form &form, bool taken) {
  const auto registers = core.registers();
  const auto depth = taken ? 0U : 1U;
  const bool two_lanes = (registers.mode1 & simd) != 0;
  const bool computed = form.branch == Branch::indirect && (!two_lanes || taken);
  const bool dual_lane = form.branch == Branch::indirect && two_lanes && taken;
  const auto &dag = registers.dag[0][dag_index];
  const auto mismatched_compute = registers.pe[0].data[0][0] != (computed ? 2 * one : 0U) ||
                                  registers.pe[1].data[0][0] != (dual_lane ? 4 * one : 0U);
  if (mismatched_compute) {
    std::cerr << "Actual FLAG LA compute: site " << std::hex << form.site() << ", pc "
              << registers.pc << ", mode " << registers.mode1 << ", taken " << taken << ", X "
              << registers.pe[0].data[0][0] << ", Y " << registers.pe[1].data[0][0] << ", index "
              << dag.index << ", modifier " << dag.modifier << std::dec << '\n';
  }
  check(registers.pc == (taken && !form.delayed ? form.target() : form.following()) &&
            registers.pc_stack_pointer == depth && registers.loop_address_depth == depth &&
            registers.loop_counter_depth == depth &&
            registers.pe[0].data[0][0] == (computed ? 2 * one : 0U) &&
            registers.pe[1].data[0][0] == (dual_lane ? 4 * one : 0U) &&
            registers.dag[0][dag_index].index == form.target() - dag_offset &&
            registers.dag[0][dag_index].modifier == dag_offset,
        "The sampled FLAG selected the wrong jump, loop pop, compute or DAG state");
}

void check_indirect_refusal(sharc::Core &core, const Form &form, const sharc::Snapshot &before) {
  core.restore(before);
  sample_pin(core, form, true);
  auto registers = core.registers();
  registers.dag[0][dag_index].index = form.following() - dag_offset;
  core.set_registers(registers);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == form.site() && result.progress == sharc::Progress{} &&
            core.registers() == registers,
        "The taken FLAG LA did not refuse the in-loop indirect target before changing state");
}

void check_delay_slots(sharc::Core &core, const Form &form, bool taken) {
  const auto saved = core.save();
  const auto finish = [&] {
    sample_pin(core, form, !taken);
    const auto result = core.run(2);
    const auto output = core.registers();
    const auto second = (output.mode1 & simd) != 0 ? 2 * one : 0U;
    check(completed(result, 2, taken ? 3 : 2) &&
              output.pc == (taken ? form.target() : form.after_slots()) &&
              output.pe[0].data[0][2] == one && output.pe[1].data[0][2] == second &&
              output.loop_address_depth == (taken ? 0U : 1U),
          "Delayed VISA LA changed its sampled pin, slot width, loop or redirect");
  };
  finish();
  const auto retired = core.state();
  core.restore(saved);
  finish();
  check(core.state() == retired, "Delayed VISA LA lost its pending slot state on replay");
  sample_pin(core, form, taken);
}

void check_installed(fixture::Program &program,
                     const sharc::NativeImage &image,
                     sharc::ExecutionMode mode,
                     const Form &form,
                     std::uint32_t context) {
  sharc::Core core(program.memory(), mode);
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(form.entry(), form.encoding);
  auto registers = core.registers();
  registers.mode1 = context;
  registers.lcntr = loop_count;
  registers.dag[0][dag_index].index = form.target() - dag_offset;
  registers.dag[0][dag_index].modifier = dag_offset;
  registers.pe[0].data[0][1] = one;
  registers.pe[1].data[0][1] = 2 * one;
  core.set_registers(registers);
  sample_pin(core, form, false);
  constexpr std::uint64_t deadline = 64;
  const auto grant = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grant.before_owner_io && completed(grant, 2, 2) && grant.last_instruction_start == 1 &&
            core.registers().pc == form.site() &&
            core.registers().loop_counter_stack[0] == loop_count,
        "The native prefix did not set up the loop before the owner boundary");
  const auto before = core.save();
  for (const bool taken : {false, true}) {
    core.restore(before);
    sample_pin(core, form, taken);
    const auto sampled = core.save();
    const auto cycles = taken && !form.delayed ? 4U : 1U;
    check(completed(core.run_until(3), 1, cycles), "The FLAG LA changed its issue timing");
    check_boundary(core, form, taken);
    const auto after = core.state();
    core.restore(sampled);
    check(completed(core.run(1), 1, cycles) && core.state() == after,
          "The FLAG LA changed under snapshot replay");
    if (form.delayed) { check_delay_slots(core, form, taken); }
    if (!taken) {
      const auto remaining = (loop_count * (form.tail() + 2)) - (form.delayed ? 4U : 2U);
      const auto next = form.forever ? form.entry() + form.full() : form.target();
      const auto depth = form.forever ? 1U : 0U;
      check(completed(core.run(remaining), remaining, remaining) && core.registers().pc == next &&
                core.registers().loop_address_depth == depth,
            "The false pin did not preserve two complete loop turns");
      if (form.forever) {
        const auto repeating = core.save();
        const auto exit = [&] {
          sample_pin(core, form, true);
          check(completed(core.run(2), 2, 5),
                "An explicit abort lost its compact prefix or branch refill");
          check_boundary(core, form, true);
        };
        exit();
        const auto final = core.state();
        core.restore(repeating);
        exit();
        check(core.state() == final, "The indefinite loop changed after restoring its state");
      }
    }
  }
  if (form.branch != Branch::direct) { check_indirect_refusal(core, form, before); }
}

void verify(const Form &form, bool preparation) {
  auto program = program_for(form);
  for (const auto mode : fixture::numeric_modes) {
    for (const auto context : {0U, simd}) {
      const sharc::CompileOptions options{
          .mode = mode, .callbacks = {}, .mode1_context = context, .owner_io_boundaries = true};
      if (preparation) {
        (void)sharc::Core::lower(program.code, options);
      } else {
        const auto image = sharc::Core::compile(program.code, options);
        try {
          check_installed(program, image, mode, form, context);
        } catch (...) {
          std::cerr << "FLAG LA fixture: PC 0x" << std::hex << form.site() << std::dec
                    << ", branch " << static_cast<unsigned>(form.branch) << ", numeric mode "
                    << static_cast<unsigned>(mode) << ", SIMD " << (context != 0)
                    << ", complemented " << form.inverted << ", delayed " << form.delayed << '\n';
          throw;
        }
      }
    }
  }
}
}

int main(int argc, char **argv) try {
  const auto option = argc == 2 ? std::string_view{argv[1]} : std::string_view{};
  const bool preparation = option == "--prepare-only" || option == "--prepare-forever";
  const bool forever_only = option == "--prepare-forever" || option == "--visa-forever-only";
  check(argc == 1 || preparation || forever_only, "Expected a loop test option or no arguments");
  for (const bool inverted : {false, true}) {
    verify({.encoding = InstructionSet::visa,
            .branch = Branch::direct,
            .inverted = inverted,
            .forever = true},
           preparation);
    if (forever_only) { continue; }
    for (const auto branch : {Branch::direct, Branch::indirect}) {
      verify({.encoding = InstructionSet::isa, .branch = branch, .inverted = inverted},
             preparation);
      verify({.encoding = InstructionSet::visa, .branch = branch, .inverted = inverted},
             preparation);
    }
    verify(
        {.encoding = InstructionSet::visa, .branch = Branch::wide_indirect, .inverted = inverted},
        preparation);
    for (const auto branch : {Branch::direct, Branch::indirect, Branch::wide_indirect}) {
      verify({.encoding = InstructionSet::visa,
              .branch = branch,
              .inverted = inverted,
              .delayed = true},
             preparation);
    }
  }
  std::cout << "FLAG loop abort " << (preparation ? "prepared" : "verified") << '\n';
} catch (const std::exception &error) {

  std::cerr << error.what() << '\n';
  return 1;
}
