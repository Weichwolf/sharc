// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <string_view>

namespace {
using fixture::check;
using fixture::completed;

constexpr std::uint32_t ram = 0x92000;
constexpr std::uint32_t word = 0x12345678;
constexpr std::uint32_t flag_level = 1;
constexpr std::uint32_t flag_enable = 2;
constexpr std::uint32_t timer_enable = 1U << 5;
constexpr std::uint64_t deadline = 32;
constexpr std::uint64_t load = 0xa00000000000 | ram;
constexpr std::uint64_t store = 0xa10000000000 | (ram + 1);
// Two successive toggles can leave the output at the original level.
constexpr std::uint64_t toggle = 0x144500000000 | flag_level;
constexpr std::uint64_t nop = 0;

struct Ram {
  sharc::Core &processor;
  std::uint64_t written{};
  std::optional<sharc::IoInstruction> read_at;
  std::optional<sharc::IoInstruction> write_at;

  sharc::Io callbacks() {
    return {.owner = this,
            .read =
                [](void *owner,
                   sharc::MemorySpace space,
                   sharc::MemoryView view,
                   std::uint32_t address,
                   std::uint64_t &value) noexcept {
                  auto &memory = *static_cast<Ram *>(owner);
                  if (space != sharc::MemorySpace::data || view != sharc::MemoryView::normal_word ||
                      address != ram) {
                    return false;
                  }
                  value = word;
                  memory.read_at = memory.processor.current_io_instruction();
                  return memory.read_at.has_value();
                },
            .write =
                [](void *owner,
                   sharc::MemorySpace space,
                   sharc::MemoryView view,
                   auto address,
                   auto value) noexcept {
                  auto &memory = *static_cast<Ram *>(owner);
                  if (space != sharc::MemorySpace::data || view != sharc::MemoryView::normal_word ||
                      address != ram + 1) {
                    return false;
                  }
                  memory.written = value;
                  memory.write_at = memory.processor.current_io_instruction();
                  return memory.write_at.has_value();
                }};
  }
};

struct LocalPublication {
  static constexpr std::uint32_t replacement = 0x96452f1b;
  std::array<std::uint32_t, 2> words{word};

  static std::uint64_t transfer(void *opaque, std::uint64_t fence, std::uint64_t settled) noexcept {
    if (fence != settled || fence != 1) { return 0; }
    static_cast<LocalPublication *>(opaque)->words.front() = replacement;
    return deadline;
  }
};

void check_linear_ram_grant(sharc::ExecutionMode mode, sharc::InstructionSet isa) {
  constexpr auto first = fixture::code_address;
  constexpr std::uint32_t visa_entry = 0x120a00;
  constexpr std::uint32_t storage = 90;
  constexpr auto direct_read = load + 2;
  constexpr auto direct_write = store + 2;
  constexpr auto direct_address = ram + 2;
  constexpr unsigned instructions = 3;
  fixture::Program program(std::array{direct_read, nop, direct_write, load, nop});
  auto &variant = program.code.variants.front();
  auto entry = first;
  auto boundary = first + instructions;
  if (isa == sharc::InstructionSet::visa) {
    constexpr std::uint64_t compact_nop = 0x000100000000;
    sharc::CodeSpan code;
    fixture::append(code, direct_read);
    fixture::append(code, compact_nop, fixture::Width::short_word);
    fixture::append(code, direct_write);
    entry = visa_entry;
    boundary = entry + static_cast<std::uint32_t>(code.parcels.size());
    fixture::append(code, load);
    fixture::append(code, compact_nop, fixture::Width::short_word);
    fixture::add_visa_code(program, entry, code.parcels);
    variant.entries = {entry};
  }
  variant.owner_boundaries = {boundary};
  variant.layout.regions.push_back(fixture::normal_region(direct_address, 2, storage));
  variant.layout.regions.push_back(
      {.first = ram, .count = 1, .storage_id = 1, .byte_stride = sizeof(word)});
  const auto image = sharc::Core::compile(
      program.code,
      {.mode = mode, .callbacks = {}, .owner_io_boundaries = true, .local_cycle_fences = true});
  LocalPublication publication;
  sharc::Core core({}, mode);
  Ram backing{.processor = core, .read_at = {}, .write_at = {}};
  auto memory = program.memory(storage, std::as_writable_bytes(std::span(publication.words)));
  memory.io = backing.callbacks();
  core.set_memory(memory);
  core.reset(entry, isa);
  static_cast<void>(core.install(image, variant.id));
  const auto beginning = core.save();
  const auto grouped = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  const auto state = core.state();
  check(grouped.before_owner_io && completed(grouped, instructions, instructions) &&
            core.registers().pc == boundary && publication.words[1] == word && !backing.read_at,
        "The direct DM grant crossed the declared owner callback boundary");

  core.restore(beginning);
  publication.words = {word, 0};
  const sharc::LocalCycleFence fence{
      .context = &publication, .advance = &LocalPublication::transfer, .first = 1};
  const auto restarted =
      core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks, fence);
  check(restarted.before_owner_io && completed(restarted, instructions, instructions) &&
            core.state() == state && publication.words.front() == LocalPublication::replacement &&
            publication.words[1] == word && !backing.read_at,
        "A local DMA boundary changed the retired direct load or the following store");
  check(completed(core.run(1), 1, 1) && backing.read_at &&
            backing.read_at->base_cycle == instructions,
        "The callback after shared DMA moved from its original issue clock");
}

void check_local_callbacks(sharc::ExecutionMode mode, sharc::InstructionSet isa) {
  constexpr auto first = fixture::code_address;
  constexpr std::uint32_t visa = 0x120a00;
  constexpr auto access_cut = 3;
  constexpr std::array words{load, nop, store, toggle, nop, toggle, nop};
  const auto visa_selected = isa == sharc::InstructionSet::visa;
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  auto entry = first;
  auto step = std::uint32_t{1};
  if (visa_selected) {
    // Embedded 48-bit instructions at consecutive VISA parcel ranges.
    sharc::CodeSpan body;
    for (auto instruction : words) { fixture::append(body, instruction); }
    fixture::add_visa_code(program, visa, body.parcels);
    entry = visa;
    step = 3;
    variant.entries = {entry};
  }
  const auto marker = entry + (6 * step);
  variant.owner_boundaries = {marker};
  for (const auto address : {ram - 2, ram, ram + 1, ram + 3}) {
    variant.layout.regions.push_back(
        {.first = address, .count = 1, .storage_id = 1, .byte_stride = sizeof(word)});
  }
  const auto image = sharc::Core::compile(
      program.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  sharc::Core core({}, mode);
  Ram backing{.processor = core, .read_at = {}, .write_at = {}};
  auto memory = program.memory();
  memory.io = backing.callbacks();
  core.set_memory(memory);
  core.reset(entry, isa);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  auto registers = core.registers();
  registers.flags = flag_enable;
  core.set_registers(registers);

  const auto ordinary = core.run_until_before_io(deadline);
  check(ordinary.before_owner_io && fixture::completed(ordinary, 0, 0) && !backing.read_at &&
            !backing.write_at && !ordinary.last_instruction_start,
        "The default grant reached a callback");
  const auto local = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(local.before_owner_io && fixture::completed(local, access_cut, access_cut) &&
            core.registers().pc == entry + (access_cut * step) &&
            core.flag_outputs() == flag_enable && backing.written == word &&
            local.last_instruction_start == access_cut - 1,
        "The local callback grant did not stop before the first FLAGS toggle");
  check(backing.read_at ==
                sharc::IoInstruction{.base_cycle = 0, .pc = entry, .variant = variant.id} &&
            backing.write_at == sharc::IoInstruction{.base_cycle = 2,
                                                     .pc = entry + (2 * step),
                                                     .variant = variant.id},
        "SHARC RAM callbacks moved from their guest issue clocks");

  check(fixture::completed(core.run(1), 1, 1), "The owner could not retire the FLAGS toggle");
  const auto saved = core.state();
  const auto pending = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(pending.before_owner_io && fixture::completed(pending, 0, 0) && core.state() == saved &&
            !pending.last_instruction_start,
        "A local grant moved a pending FLAGS effect");
  check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == (flag_enable | flag_level),
        "The ordinary grant did not publish the delayed FLAGS output");
  const auto next = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(next.before_owner_io && fixture::completed(next, 0, 0), "The second FLAGS write escaped");

  constexpr auto second_toggle_cycles = 1;
  check(fixture::completed(core.run(second_toggle_cycles), 1, 1),
        "The ordinary grant did not retire the second FLAGS write");
  const auto marker_cut = core.run_until_before_io(deadline);
  check(marker_cut.before_owner_io && fixture::completed(marker_cut, 0, 0) &&
            core.registers().pc == marker,
        "The ordinary I/O grant crossed its declared boundary");
  const auto held_marker =
      core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(held_marker.before_owner_io && fixture::completed(held_marker, 0, 0),
        "A local grant escaped an unsettled FLAG while yielded");

  core.reset(entry, isa);
  registers = core.registers();
  registers.mode2 = timer_enable;
  core.set_registers(registers);
  const auto timer = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(timer.before_owner_io && fixture::completed(timer, 0, 0),
        "A local grant moved an active core timer");
}

struct TransferFences {
  static constexpr std::uint32_t second_word = 0x76543210;
  static constexpr std::uint32_t third_word = 0x5a2b1c;
  static constexpr unsigned first_fence = 2, second_fence = 4, end = 6;
  std::array<std::uint32_t, 4> cells{word};
  unsigned delivered{};
  bool stop{};

  static std::uint64_t transfer(void *opaque, std::uint64_t fence, std::uint64_t settled) noexcept {
    auto &event = *static_cast<TransferFences *>(opaque);
    if (fence != settled) { return 0; }
    if (event.delivered == 0 && fence == first_fence && event.cells[1] == word) {
      ++event.delivered;
      event.cells[0] = second_word;
      return event.stop ? 0 : second_fence;
    }
    if (event.delivered == 1 && fence == second_fence && event.cells[2] == second_word) {
      ++event.delivered;
      event.cells[0] = third_word;
      return end;
    }
    return 0;
  }
};

void check_local_cycle_fences(sharc::ExecutionMode mode, sharc::InstructionSet isa) {
  constexpr unsigned storage = 3;
  constexpr std::array words{load, store, load, store + 1, load, store + 2, nop};
  constexpr auto finish = TransferFences::end;
  constexpr auto first = TransferFences::first_fence;
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  auto entry = fixture::code_address;
  auto width = 1U;
  if (isa == sharc::InstructionSet::visa) {
    constexpr std::uint32_t visa_entry = 0x120a40;
    sharc::CodeSpan body;
    for (const auto instruction : words) { fixture::append(body, instruction); }
    fixture::add_visa_code(program, visa_entry, body.parcels);
    entry = visa_entry;
    width = 3;
    variant.entries = {entry};
  }
  variant.layout.regions.push_back(fixture::normal_region(ram, 4, storage));
  const auto image = sharc::Core::compile(program.code,
                                          {.mode = mode,
                                           .memory_mode = sharc::CompileOptions::MemoryMode::direct,
                                           .callbacks = {},
                                           .owner_io_boundaries = true,
                                           .local_cycle_fences = true});
  TransferFences fences;
  sharc::Core core(program.memory(storage, std::as_writable_bytes(std::span(fences.cells))), mode);
  core.reset(entry, isa);
  static_cast<void>(core.install(image, variant.id));
  constexpr auto latched_dag_overflow = 1U << 20;
  auto registers = core.registers();
  registers.irptl = latched_dag_overflow;
  core.set_registers(registers);
  const auto initial = core.save();
  const auto run = [&] {
    return core.run_until_before_io(
        finish,
        sharc::OwnerIoPolicy::local_callbacks,
        {.context = &fences, .advance = TransferFences::transfer, .first = first});
  };
  const auto complete = run();
  check(fixture::completed(complete, finish, finish) &&
            complete.last_instruction_start == finish - 1 && fences.delivered == 2 &&
            fences.cells == std::array{TransferFences::third_word,
                                       word,
                                       TransferFences::second_word,
                                       TransferFences::third_word} &&
            core.registers().pc == entry + (finish * width) &&
            core.registers().irptl == latched_dag_overflow,
        "Native fence did not order both local writes before the next packet");
  core.restore(initial);
  fences = {.stop = true};
  const auto stopped = run();
  check(fixture::completed(stopped, first, first) && fences.delivered == 1 &&
            core.registers().pc == entry + first * width && fences.cells[2] == 0,
        "Native fence did not return at the owner's requested stop");

  // A pending timer remains an instruction boundary even while masked.
  core.restore(initial);
  fences = {};
  constexpr auto latched_timer = 1U << 4;
  registers = core.registers();
  registers.irptl = latched_timer;
  core.set_registers(registers);
  const auto masked_timer = run();
  check(fixture::completed(masked_timer, first, first) && fences.delivered == 0 &&
            core.registers().pc == entry + (first * width) &&
            core.registers().irptl == latched_timer,
        "Native fence bypassed the pending timer's existing instruction boundary");
}

struct SequencerFence {
  static constexpr unsigned issues = 16, final_control = issues + 1;
  std::array<std::uint32_t, 3> cells{};
  unsigned calls{};
  unsigned stop{};

  static std::uint64_t serve(void *data, std::uint64_t deadline, std::uint64_t now) noexcept {
    auto &owner = *static_cast<SequencerFence *>(data);
    // The second delay slot retires with a one-clock refill.
    const auto index = ++owner.calls;
    const auto due = index + static_cast<unsigned>(index > 3);
    const auto settled = index + static_cast<unsigned>(index >= 3);
    if (deadline != due || now != settled || now >= final_control) { return 0; }
    owner.cells[0] = settled;
    return owner.calls == owner.stop ? 0 : now + 1;
  }
};

void check_sequencer_grants(sharc::ExecutionMode mode, sharc::InstructionSet isa) {
  constexpr std::uint32_t visa_entry = 0x120ac0;
  constexpr unsigned storage = 7;
  const bool visa = isa == sharc::InstructionSet::visa;
  const auto entry = visa ? visa_entry : fixture::code_address;
  const unsigned width = visa ? 3U : 1U;
  constexpr std::uint64_t jump_delayed = 0x063e04000000;
  constexpr std::uint64_t twice = 0x0c0002000000;
  // JUMP (DB), two slots, a skipped load, then two turns of six words.
  // Local publications must reach the slot and both loop loads at 1, 5 and 11.
  const std::array words{jump_delayed | (entry + 4 * width),
                         load,
                         store,
                         load,
                         twice | (std::uint64_t{6} * width),
                         load,
                         store + 1,
                         nop,
                         nop,
                         nop,
                         nop,
                         toggle,
                         nop};
  constexpr auto end = SequencerFence::final_control;
  constexpr auto count = SequencerFence::issues;
  constexpr std::array<std::uint32_t, 3> expected{16, 1, 11};
  constexpr std::array unused{nop};
  fixture::Program program(visa ? std::span<const std::uint64_t>(unused)
                                : std::span<const std::uint64_t>(words));
  auto &variant = program.code.variants.front();
  if (visa) {
    sharc::CodeSpan code;
    for (const auto instruction : words) { fixture::append(code, instruction); }
    fixture::add_visa_code(program, entry, code.parcels);
    variant.entries = {entry};
  }
  variant.layout.regions.push_back(fixture::normal_region(ram, 3, storage));
  const auto image = sharc::Core::compile(
      program.code,
      {.mode = mode, .callbacks = {}, .owner_io_boundaries = true, .local_cycle_fences = true});
  SequencerFence owner;
  sharc::Core core(program.memory(storage, std::as_writable_bytes(std::span(owner.cells))), mode);
  core.reset(entry, isa);
  static_cast<void>(core.install(image, variant.id));
  const auto initial = core.save();
  const auto run = [&](unsigned first) {
    return core.run_until_before_io(
        end + 1,
        sharc::OwnerIoPolicy::local_callbacks,
        {.context = &owner, .advance = SequencerFence::serve, .first = first});
  };
  for (unsigned cut = 1; cut < count; ++cut) {
    owner = {.stop = cut};
    core.restore(initial);
    const auto clocks = cut + static_cast<unsigned>(cut >= 3);
    const auto start = cut - 1 + static_cast<unsigned>(cut > 3);
    const auto partial = run(1);
    check(completed(partial, cut, clocks) && owner.calls == cut &&
              partial.last_instruction_start == start,
          "Local stop lost its pending jump, loop or final issue time");
    const auto rest = run(clocks + 1);
    check(completed(rest, count - cut, end - clocks) && owner.calls == count - 1 &&
              owner.cells == expected && core.registers().pc == entry + 11 * width &&
              core.registers().loop_counter_depth == 0 && core.registers().loop_address_depth == 0,
          "Resumed local grant changed a delay slot, loop transfer or control boundary");
  }
  const auto final = core.state();
  owner = {};
  core.restore(initial);
  const auto together = run(1);
  check(completed(together, count, end) && owner.calls == count - 1 &&
            together.last_instruction_start == end - 1 && core.state() == final &&
            owner.cells == expected,
        "Native continuation bypassed a sequencer fence");
}

void check_local_cycle_interrupt_boundary(sharc::ExecutionMode mode,
                                          sharc::InstructionSet isa,
                                          bool split) {
  constexpr auto alignment_monitor = 1U << 21;
  constexpr auto illegal_input = 1U << 2;
  constexpr auto odd_word = ram + 1;
  constexpr std::uint64_t odd_long_load = 0x108000000000 | odd_word;
  constexpr std::array words{odd_long_load, nop, nop, nop};
  constexpr unsigned storage = 5;
  constexpr unsigned finish = 4;
  const auto code = std::span(words);
  fixture::Program program(code.first(split ? 1 : words.size()));
  auto &variant = program.code.variants.front();
  auto entry = fixture::code_address;
  auto width = 1U;
  if (isa == sharc::InstructionSet::visa) {
    constexpr std::uint32_t visa_entry = 0x120a80;
    sharc::CodeSpan body;
    for (const auto instruction : words) { fixture::append(body, instruction); }
    const auto parcels = std::span(body.parcels);
    if (split) {
      fixture::add_visa_code(program, visa_entry, parcels.first(3));
      fixture::add_visa_code(program, visa_entry + 3, parcels.subspan(3));
    } else {
      fixture::add_visa_code(program, visa_entry, parcels);
    }
    entry = visa_entry;
    width = 3;
    variant.entries = {entry};
  } else if (split) {
    program.add_span(entry + 1, code.subspan(1));
  }
  // An adjacent declared entry executes through the native transfer ABI.
  if (split) { variant.entries.push_back(entry + width); }
  variant.layout.regions.push_back(fixture::normal_region(ram, 3, storage));
  const auto native = sharc::Core::compile(
      program.code,
      {.mode = mode, .callbacks = {}, .owner_io_boundaries = true, .local_cycle_fences = true});
  std::array<std::uint32_t, 3> memory{0, 14, 9};
  sharc::Core core(program.memory(storage, std::as_writable_bytes(std::span(memory))), mode);
  core.reset(entry, isa);
  static_cast<void>(core.install(native, variant.id));
  auto registers = core.registers();
  registers.mode2 = alignment_monitor;
  core.set_registers(registers);
  bool called{};
  const sharc::LocalCycleFence fence{
      .context = &called,
      .advance = [](void *opaque, std::uint64_t, std::uint64_t) noexcept -> std::uint64_t {
        *static_cast<bool *>(opaque) = true;
        return finish;
      },
      .first = 1};
  const auto stopped =
      core.run_until_before_io(finish, sharc::OwnerIoPolicy::local_callbacks, fence);
  check(fixture::completed(stopped, 1, 1) && !called && core.registers().pc == entry + width &&
            core.registers().irptl == illegal_input,
        split ? "A native transfer lost the memory interrupt before a local fence"
              : "A native memory interrupt was hidden behind a local clock continuation");
}

void check_external_owner_handoff() {
  constexpr auto entry = fixture::code_address;
  constexpr auto target = entry + 8;
  constexpr std::uint64_t jump = 0x063e00000000 | target;
  constexpr std::uint64_t branch_clocks = 4;
  fixture::Program first(std::array{jump});
  first.code.variants.front().owner_boundaries = {target};
  const auto image =
      sharc::Core::compile(first.code, {.callbacks = {}, .owner_io_boundaries = true});
  sharc::Core core(first.memory());
  core.reset(entry);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  const auto initial = core.save();
  const auto ordinary = core.run_until(deadline);
  check(ordinary.has_fault && ordinary.fault.reason == sharc::FaultReason::undeclared_entry,
        "An ordinary run accepted an external owner handoff");
  core.restore(initial);

  const auto handoff = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(handoff.before_owner_io && fixture::completed(handoff, 1, branch_clocks) &&
            handoff.last_instruction_start == 0 && core.registers().pc == target,
        "The owner did not receive the retired jump before fetching the new image");

  fixture::Program successor(std::array{nop});
  successor.add_span(target, std::array{nop});
  successor.code.variants.front().entries = {target};
  const auto next = sharc::Core::compile(successor.code);
  core.set_memory(successor.memory());
  static_cast<void>(core.install(next, fixture::Program::variant_id));
  check(fixture::completed(core.run_until(branch_clocks + 1), 1, 1) &&
            core.registers().pc == target + 1,
        "The next prepared image did not continue from the handoff");
}

void check_branch_retirement_clock() {
  constexpr auto target = fixture::code_address + 2;
  constexpr std::uint64_t jump = 0x063e00000000 | target;
  constexpr std::array words{jump, nop, nop, nop};
  constexpr std::uint64_t branch_clocks = 4;
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  variant.owner_boundaries = {target};
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .owner_io_boundaries = true});
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  fixture::install(core, image, registers);
  const auto initial = core.save();
  const auto scalar = core.run(1);
  check(fixture::completed(scalar, 1, branch_clocks) && core.registers().pc == target,
        "The scalar owner did not pay the immediate JUMP refill clocks");
  const auto at_target = core.registers();
  core.restore(initial);

  const auto grouped = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grouped.before_owner_io && fixture::completed(grouped, 1, branch_clocks) &&
            grouped.last_instruction_start == 0 && core.registers() == at_target,
        "The last retired instruction started before its JUMP refill clocks");
  const auto held = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(held.before_owner_io && fixture::completed(held, 0, 0) && !held.last_instruction_start,
        "A zero-work grant reused the previous retirement stamp");
}

enum class Jump : std::uint8_t { absolute, dag };

void check_group_retirement_clock(Jump form, bool prepare_only) {
  constexpr auto target = fixture::code_address + 4;
  constexpr std::uint64_t absolute = 0x063e00000000 | target;
  constexpr std::uint64_t via_i8 = 0x083e00000000; // JUMP (M8,I8)
  constexpr std::uint64_t prefix_clocks = 2;
  constexpr std::uint64_t jump_clocks = 4;
  const std::array words{
      fixture::immediate(0, 9), nop, form == Jump::dag ? via_i8 : absolute, nop, nop};
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(target);
  variant.owner_boundaries = {target};
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .owner_io_boundaries = true});
  if (prepare_only) { return; }
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  registers.dag[0][8].index = target;
  fixture::install(core, image, registers);
  const auto initial = core.save();
  for (std::uint64_t i = 0; i < prefix_clocks; ++i) {
    check(fixture::completed(core.run(1), 1, 1), "The scalar prefix took an unexpected clock");
  }
  check(fixture::completed(core.run(1), 1, jump_clocks) && core.registers().pc == target,
        "The scalar JUMP did not reach the owner boundary");
  const auto expected = core.registers();
  core.restore(initial);

  const auto grant = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grant.before_owner_io &&
            fixture::completed(grant, prefix_clocks + 1, prefix_clocks + jump_clocks) &&
            grant.last_instruction_start == prefix_clocks && core.registers() == expected,
        "The grouped prefix or native dispatch lost the JUMP issue clock");
}

void check_stalled_prefix_clock(bool prepare_only) {
  constexpr auto entry = fixture::code_address;
  constexpr auto marker = entry + 4;
  constexpr unsigned i7 = 0x17;
  constexpr std::uint32_t initial_index = 0x00123456;
  constexpr std::uint64_t modify_i7_by_one = 0x160700000001;
  constexpr std::uint64_t jump = 0x063e00000000 | marker;
  constexpr std::uint64_t load_clocks = 1;
  constexpr std::uint64_t modify_clocks = 3;
  constexpr std::uint64_t jump_clocks = 4;
  constexpr auto jump_start = load_clocks + modify_clocks;
  constexpr auto elapsed = jump_start + jump_clocks;
  constexpr std::array words{
      fixture::immediate(i7, initial_index), modify_i7_by_one, jump, nop, nop};
  fixture::Program program(words);
  program.code.variants.front().owner_boundaries = {marker};
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .owner_io_boundaries = true});
  if (prepare_only) { return; }
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = entry;
  fixture::install(core, image, registers);
  const auto initial = core.save();
  constexpr auto local = sharc::OwnerIoPolicy::local_callbacks;

  const auto load_step = core.run_until_before_io(load_clocks, local);
  check(fixture::completed(load_step, 1, load_clocks) && load_step.last_instruction_start == 0 &&
            core.registers().pc == entry + 1,
        "The first grant did not reach the I7 dependency");
  const auto stalled_step = core.run_until_before_io(jump_start, local);
  check(fixture::completed(stalled_step, 1, modify_clocks) &&
            stalled_step.last_instruction_start == 0 && core.registers().pc == entry + 2 &&
            core.registers().dag[0][7].index == initial_index + 1,
        "MODIFY did not retain its two-clock DAG interlock across the boundary");
  const auto final_step = core.run_until_before_io(deadline, local);
  check(final_step.before_owner_io && fixture::completed(final_step, 1, jump_clocks) &&
            final_step.last_instruction_start == 0 && core.registers().pc == marker,
        "The split grant did not reach the owner marker");
  const auto at_marker = core.state();
  core.restore(initial);

  const auto grouped = core.run_until_before_io(deadline, local);
  check(grouped.before_owner_io && fixture::completed(grouped, 3, elapsed) &&
            grouped.last_instruction_start == jump_start && core.state() == at_marker,
        "The grouped JUMP issue clock lost the stalls of the preceding instruction");
}

void check_fixed_point_retirement_clock(bool prepare_only) {
  constexpr std::uint64_t jump = 0x063e00000000 | fixture::code_address;
  constexpr std::array words{jump};
  constexpr std::uint64_t turns = 4;
  constexpr std::uint64_t turn_clocks = 4;
  constexpr auto total = turns * turn_clocks;
  fixture::Program program(words);
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .owner_io_boundaries = true});
  if (prepare_only) { return; }
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  fixture::install(core, image, registers);
  const auto initial = core.save();
  for (std::uint64_t i = 0; i < turns; ++i) {
    check(fixture::completed(core.run(1), 1, turn_clocks),
          "A scalar fixed-point turn did not pay its refill clocks");
  }
  const auto expected = core.registers();
  core.restore(initial);

  const auto grant = core.run_until_before_io(total, sharc::OwnerIoPolicy::local_callbacks);
  check(fixture::completed(grant, turns, total) &&
            grant.last_instruction_start == total - turn_clocks && core.registers() == expected,
        "The grouped fixed-point loop moved the start of its last turn");
}

void check_interrupt_return_boundary(bool prepare_only) {
  constexpr auto entry = fixture::code_address;
  constexpr sharc::InterruptRequest irq2{.source = 8, .vector = entry + 0x10};
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::uint64_t return_clocks = 4;
  fixture::Program program(std::array{nop});
  program.add_span(irq2.vector, std::array{nop, rti});
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .owner_io_boundaries = true});
  if (prepare_only) { return; }
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = entry;
  registers.mode1 = interrupt_enable;
  registers.imask |= 1U << irq2.source;
  fixture::install(core, image, registers);
  core.latch_interrupt(irq2.source);
  core.interrupt(irq2);
  const auto in_handler = core.save();

  check(fixture::completed(core.run(1), 1, 1) && fixture::completed(core.run(1), 1, return_clocks),
        "The scalar IRQ2 handler did not return after its NOP and RTI");
  const auto returned = core.state();
  core.restore(in_handler);
  constexpr auto local = sharc::OwnerIoPolicy::local_callbacks;
  const auto grant = core.run_until_before_io(deadline, local);
  const auto held = core.state();
  check(grant.before_owner_io && fixture::completed(grant, 1, 1) &&
            grant.last_instruction_start == 0 && held.registers.pc == irq2.vector + 1 &&
            held.registers.pc_stack_pointer == 1 && held.registers.status_depth == 1,
        "The local grant retired RTI or changed the pending interrupt frame");
  const auto snapshot = core.save();
  const auto blocked = core.run_until_before_io(deadline, local);
  check(blocked.before_owner_io && fixture::completed(blocked, 0, 0) &&
            !blocked.last_instruction_start && core.state() == held,
        "An additional local grant changed the held interrupt return");
  core.restore(snapshot);
  check(fixture::completed(core.run(1), 1, return_clocks) && core.state() == returned &&
            core.registers().pc == entry && core.registers().pc_stack_pointer == 0 &&
            core.registers().status_depth == 0 && !core.interrupt_latched(irq2.source),
        "The owner could not complete the held RTI with its original clocks and frame");
}
}

int main(int argc, char **argv) try {
  if (argc == 2 && std::string_view(argv[1]) == "--local-cycle-fences") {
    for (const auto mode : fixture::numeric_modes) {
      for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
        check_local_cycle_fences(mode, isa);
        check_local_cycle_interrupt_boundary(mode, isa, false);
        check_local_cycle_interrupt_boundary(mode, isa, true);
        check_sequencer_grants(mode, isa);
      }
    }
    return 0;
  }
  const bool prepare_only = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
  check(prepare_only || argc == 1, "Expected --prepare-only or no arguments");
  for (const auto jump : {Jump::absolute, Jump::dag}) {
    check_group_retirement_clock(jump, prepare_only);
  }
  check_stalled_prefix_clock(prepare_only);
  check_fixed_point_retirement_clock(prepare_only);
  check_interrupt_return_boundary(prepare_only);
  if (prepare_only) { return 0; }
  check_branch_retirement_clock();
  check_external_owner_handoff();
  for (const auto mode : fixture::numeric_modes) {
    for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      check_local_callbacks(mode, isa);
      check_linear_ram_grant(mode, isa);
      check_local_cycle_interrupt_boundary(mode, isa, true);
      check_sequencer_grants(mode, isa);
    }
  }
} catch (const std::exception &error) {

  std::cerr << error.what() << '\n';
  return 1;
}
