// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <sharc/core.hpp>
#include <string_view>
#include <vector>

namespace {
using fixture::check;
using fixture::completed;

constexpr auto entry = fixture::code_address;
constexpr std::uint32_t visa_handler = 0x120513;
constexpr sharc::InterruptRequest irq2{.source = 8, .vector = entry + 0x10};
constexpr sharc::InterruptRequest p6{.source = 17, .vector = entry + 0x20};
constexpr std::uint32_t irq2_mask = 1U << 8;
constexpr std::uint32_t p6_enable = 1U << 10;
constexpr std::uint32_t p6_active = 1U << 20;
constexpr std::uint32_t interrupt_enable = 1U << 12;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t pin0 = 1;
constexpr std::uint32_t output0 = 2;
constexpr std::uint64_t one = 1U << 8;
constexpr std::uint64_t rti = 0x0b3e00000000;

struct Form {
  sharc::InterruptRequest source;
  bool visa;
  bool otherwise;
  bool inverted;
  bool delayed{};

  [[nodiscard]] bool saves_status() const { return source.source == irq2.source; }

  [[nodiscard]] std::uint32_t width() const { return visa ? 3 : 1; }

  [[nodiscard]] std::uint32_t handler() const { return visa ? visa_handler : source.vector; }
};

fixture::Program program_for(const Form &form) {
  constexpr auto flag0_rti = 0x0b1200000000ULL;
  constexpr auto inverted = 1ULL << 37;
  constexpr auto else_compute = 1ULL << 25;
  constexpr auto add = fixture::add(2, 2, 3) & 0x7fffff;
  constexpr auto delayed = 1ULL << 26;
  const auto returned = flag0_rti | (form.inverted ? inverted : 0) |
                        (form.otherwise ? else_compute : 0) | (form.delayed ? delayed : 0) | add;
  std::vector<std::uint64_t> words{returned};
  if (form.delayed) {
    words.push_back(fixture::add(4, 4, 3));
    words.push_back(fixture::add(5, 5, 3));
  }
  words.push_back(rti);
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().interrupt_vectors.push_back(form.source);
  if (form.visa) {
    constexpr auto enter_visa = 0x063e00000000ULL | visa_handler;
    program.add_span(form.source.vector, std::array<std::uint64_t, 1>{enter_visa});
    sharc::CodeSpan instructions;
    for (auto word : words) { fixture::append(instructions, word); }
    fixture::add_visa_code(program, visa_handler, instructions.parcels);
  } else {
    program.add_span(form.source.vector, words);
  }
  return program;
}

struct Input {
  std::uint32_t mode;
  bool high;
  std::uint32_t mode_mask{simd};
};

sharc::Registers
enter_handler(sharc::Core &core, const sharc::NativeImage &image, const Form &form, Input input) {
  core.reset(entry);
  (void)core.install(image, fixture::Program::variant_id);
  auto initial = core.registers();
  initial.mode1 = input.mode | interrupt_enable;
  // IRQ2 saves MODE1, then clears the bits selected by MMASK. Test the
  // default SISD handler and a handler with MODE1.PEYEN held across entry.
  initial.mmask = input.mode_mask;
  initial.imask |= irq2_mask;
  initial.lirptl = p6_enable;
  initial.flags = output0 | (input.high ? pin0 : 0);
  initial.flag_latches = input.high ? 0 : pin0;
  initial.pe[0].data[0][2] = 3 * one;
  initial.pe[0].data[0][3] = one;
  initial.pe[1].data[0][2] = 7 * one;
  initial.pe[1].data[0][3] = 2 * one;
  initial.pe[0].astat = 1;
  initial.pe[1].astat = 2;
  core.set_registers(initial);
  core.latch_interrupt(form.source.source);
  core.interrupt(form.source);
  if (form.visa) { check(completed(core.run(1), 1, 4), "The interrupt vector did not enter VISA"); }
  return initial;
}

void verify_installed(fixture::Program &program,
                      const sharc::NativeImage &image,
                      const Form &form,
                      sharc::ExecutionMode mode,
                      Input input) {
  sharc::Core core(program.memory(), mode);
  const auto initial = enter_handler(core, image, form, input);
  const auto before = core.save();
  const bool taken = input.high != form.inverted;
  const auto handler_mode = initial.mode1 & ~(form.saves_status() ? initial.mmask : 0U);
  check(core.registers().mode1 == handler_mode, "IRQ entry did not apply its expected MMASK");
  const bool dual = (handler_mode & simd) != 0;
  const bool compute_x = form.otherwise ? !taken : !dual || taken;
  const bool compute_y = dual && (form.otherwise ? !taken : taken);
  check(core.registers().pc == form.handler() && completed(core.run(1), 1, taken ? 4U : 1U),
        "FLAG RTI changed the instruction issue or return refill");
  auto after = core.registers();
  check(after.pc == (taken ? entry : form.handler() + form.width()) &&
            after.pe[0].data[0][2] == (compute_x ? 4U : 3U) * one &&
            after.pe[1].data[0][2] == (compute_y ? 9U : 7U) * one,
        "FLAG RTI selected the wrong target or compute lanes");
  if (!taken) {
    check(after.pc_stack_pointer == 1 &&
              after.status_depth == static_cast<unsigned>(form.saves_status()) &&
              (form.saves_status() ? after.imaskp == irq2_mask
                                   : after.lirptl == (p6_enable | p6_active)),
          "Untaken FLAG RTI changed the saved frame or active source");
    check(completed(core.run(1), 1, 4), "The fallback RTI failed to complete the source");
    after = core.registers();
  }
  check(after.pc == entry && core.state().instruction_set == sharc::InstructionSet::isa &&
            after.pc_stack_pointer == 0 && after.status_depth == 0 && after.imaskp == 0 &&
            after.lirptl == p6_enable && after.mode1 == initial.mode1 &&
            after.flags == initial.flags &&
            (!form.saves_status() || (after.pe[0].astat == initial.pe[0].astat &&
                                      after.pe[1].astat == initial.pe[1].astat)),
        "The return failed to restore the interrupted context and clear its source");
  const auto complete = core.state();
  core.restore(before);
  check(completed(core.run(taken ? 1 : 2), taken ? 1U : 2U, taken ? 4U : 5U) &&
            core.state() == complete,
        "The FLAG return changed after snapshot and grouped replay");
}

void verify_delayed(fixture::Program &program,
                    const sharc::NativeImage &image,
                    const Form &form,
                    sharc::ExecutionMode mode,
                    Input input) {
  sharc::Core core(program.memory(), mode);
  const auto initial = enter_handler(core, image, form, input);
  const bool taken = input.high != form.inverted;
  const bool dual = (initial.mode1 & simd) != 0;
  const bool calculate_x = form.otherwise ? !taken : !dual || taken;
  const bool calculate_y = dual && (form.otherwise ? !taken : taken);
  // The pin is sampled at issue. Delayed P6 return clears service before
  // either slot, and a later pin change cannot redirect the saved return.
  check(completed(core.run(1), 1, 1) && core.registers().pc == form.handler() + form.width(),
        "Delayed FLAG RTI did not reach its first slot on the next clock");
  auto feedback = core.registers();
  check(feedback.pe[0].data[0][2] == (calculate_x ? 4U : 3U) * one &&
            feedback.pe[1].data[0][2] == (calculate_y ? 9U : 7U) * one &&
            feedback.pc_stack_pointer == static_cast<unsigned>(!taken) &&
            feedback.lirptl == (taken ? p6_enable : (p6_enable | p6_active)),
        "Delayed FLAG RTI selected the wrong compute or acknowledged P6 at the wrong boundary");
  feedback.flags ^= pin0;
  core.set_registers(feedback);
  const auto slots = core.save();
  const auto clocks = taken ? 3U : 2U;
  check(completed(core.run(2), 2, clocks) &&
            core.registers().pc == (taken ? entry : form.handler() + (3 * form.width())) &&
            core.registers().pe[0].data[0][4] == one && core.registers().pe[0].data[0][5] == one &&
            core.registers().pe[1].data[0][4] == (dual ? 2 * one : 0) &&
            core.registers().pe[1].data[0][5] == (dual ? 2 * one : 0),
        "Delayed FLAG RTI lost its latched predicate or slot effects");
  const auto continued = core.state();
  core.restore(slots);
  check(completed(core.run(2), 2, clocks) && core.state() == continued,
        "Delaying from the same FLAG snapshot changed the return");
  if (!taken) { check(completed(core.run(1), 1, 4), "Fallback RTI missed the live P6 frame"); }
  check(core.registers().pc == entry &&
            core.state().instruction_set == sharc::InstructionSet::isa &&
            core.registers().lirptl == p6_enable && core.registers().pc_stack_pointer == 0 &&
            core.registers().mode1 == initial.mode1 && core.registers().flags == feedback.flags,
        "Delayed FLAG RTI did not recover the P6 continuation and supplied pin level");
}

void qualify(const Form &form, bool prepare_only, bool install_only) {
  auto program = program_for(form);
  for (const auto mode : fixture::numeric_modes) {
    const sharc::CompileOptions options{
        .mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}};
    if (prepare_only) {
      (void)sharc::Core::lower(program.code, options);
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    if (install_only) {
      sharc::Core core(program.memory(), mode);
      core.reset(entry);
      (void)core.install(image, fixture::Program::variant_id);
      continue;
    }
    for (const auto context : {0U, simd}) {
      for (const bool high : {false, true}) {
        if (form.delayed) {
          verify_delayed(program, image, form, mode, {.mode = context, .high = high});
          continue;
        }
        verify_installed(program, image, form, mode, {.mode = context, .high = high});
        if (context == simd && form.saves_status()) {
          verify_installed(
              program, image, form, mode, {.mode = context, .high = high, .mode_mask = 0});
        }
      }
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const auto option = argc == 2 ? std::string_view(argv[1]) : std::string_view{};
    const bool prepare_only = option == "--prepare-only";
    const bool install_only = option == "--install-only";
    check(argc == 1 || prepare_only || install_only, "Unexpected FLAG RTI fixture option");
    for (const auto source : {irq2, p6}) {
      for (const bool visa : {false, true}) {
        for (const bool otherwise : {false, true}) {
          qualify({.source = source, .visa = visa, .otherwise = otherwise, .inverted = visa},
                  prepare_only,
                  install_only);
          if (source.source == p6.source) {
            qualify({.source = source,
                     .visa = visa,
                     .otherwise = otherwise,
                     .inverted = visa,
                     .delayed = true},
                    prepare_only,
                    install_only);
          }
        }
      }
    }
  });
}
