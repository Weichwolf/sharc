// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "sharc/core.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace {
constexpr unsigned full_width = 48, wide_width = 32;
constexpr unsigned register_offset_type = 3;
constexpr unsigned immediate_offset_type = 4;
constexpr unsigned immediate_shift_type = 6;
constexpr unsigned register_modify_type = 7;
constexpr unsigned absolute_memory_type = 14;
constexpr unsigned indexed_memory_type = 15;
constexpr unsigned immediate_store_type = 16;
constexpr unsigned immediate_move_type = 17, index_modify_type = 19, nop_type = 21, idle_type = 22;
constexpr unsigned return_type = 11, flush_cache_type = 20;
constexpr std::uint64_t classic_branch = 0xc00000001123;
constexpr std::uint64_t full_rframe = 0x190000000000, short_rframe = 0x190100000000;
constexpr std::uint16_t compact_immediate_head = 0x0f81;
constexpr std::uint16_t immediate_high = 0x1234, immediate_low = 0xabcd;
constexpr std::uint16_t conditional_compute_head = 0x013e, add_operands = 0x1123;
constexpr std::uint16_t immediate_shift_head = 0x023e, reserved_prefix_head = 0x0300;
constexpr std::uint32_t next_classic_pc = 0x101, next_visa_pc = 0x103;
constexpr std::uint32_t last_pc = 0xffffff, immediate_value = 0xdeadbeef;
constexpr std::uint8_t first_invalid_interrupt_source = 42;
using fixture::check;
using sharc::Core;
using sharc::FaultReason;
using sharc::InstructionSet;

sharc::Fault refusal(const sharc::CodeImage &image, const sharc::CompileOptions &options = {}) {
  try {
    const auto semantic = Core::lower(image, options);
    (void)semantic;
  } catch (const sharc::PreparationError &error) {
    check(std::string(error.what()).contains(error.fault().identity), "diagnostic lacks identity");
    check(std::string(error.what()).contains(std::to_string(error.fault().address)),
          "diagnostic lacks PC");
    return error.fault();
  }
  check(false, "an instruction expected to refuse preparation was lowered");
  return {};
}

constexpr std::uint64_t visa_one_instruction_do_eq = 0x0e0000000003;

struct Format {
  std::uint64_t word;
  unsigned type, bits;
};

void verify_visa_format(const Format &item, const std::string &name) {
  constexpr unsigned short_width = 16;
  constexpr unsigned parallel_memory_type = 1;
  constexpr unsigned compute_type = 2;
  constexpr unsigned register_move_type = 5;
  constexpr unsigned direct_type = 8;
  constexpr unsigned computed_branch_type = 9;
  constexpr unsigned counted_type = 12;
  const auto visa =
      fixture::image(InstructionSet::visa, item.word, static_cast<fixture::Width>(item.bits));
  const bool shared = item.type == parallel_memory_type || item.type == direct_type ||
                      item.type == computed_branch_type || item.type == absolute_memory_type ||
                      item.type == register_offset_type || item.type == immediate_offset_type ||
                      item.type == immediate_move_type || item.type == register_move_type ||
                      item.type == register_modify_type || item.type == index_modify_type ||
                      item.type == immediate_shift_type || item.type == return_type;
  const bool compact = item.bits == wide_width &&
                       (item.type == immediate_move_type || item.type == register_move_type ||
                        item.type == register_modify_type || item.type == register_offset_type ||
                        item.type == immediate_offset_type || item.type == parallel_memory_type ||
                        item.type == computed_branch_type);
  const bool rframe = item.word == full_rframe || item.word == short_rframe;
  if (rframe || item.type == nop_type || item.type == compute_type ||
      item.type == indexed_memory_type || item.type == idle_type ||
      item.type == immediate_store_type || item.type == flush_cache_type ||
      (item.bits == full_width && shared) || compact ||
      (item.bits == short_width &&
       (item.type == return_type || item.type == register_offset_type))) {
    check(!Core::lower(visa).exports().empty(), "qualified VISA form failed preparation");
    return;
  }
  const auto fault = refusal(visa);
  const bool missing_loop_body =
      item.type == counted_type || item.word == visa_one_instruction_do_eq;
  const auto expected =
      missing_loop_body ? FaultReason::undeclared_entry : FaultReason::unsupported_instruction;
  check(fault.reason == expected, "VISA " + name + " has the wrong preparation fault");
  check(fault.instruction_bits == item.bits && fault.instruction == item.word,
        "wrong width or MSB alignment");
  check(fault.detail.starts_with(name), "wrong instruction class");
}

void formats() {
  // Synthetic field combinations cover every documented top-level format.
  constexpr std::uint64_t standalone_shift = 0x020000001123;
  constexpr std::array cases{Format{.word = 0x200000001123, .type = 1, .bits = 48},
                             Format{.word = 0x2000003f0000, .type = 1, .bits = 32},
                             Format{.word = 0x013e00001123, .type = 2, .bits = 48},
                             Format{.word = 0x018011230000, .type = 2, .bits = 32},
                             Format{.word = 0xc01200000000, .type = 2, .bits = 16},
                             Format{.word = 0x400000001123, .type = 3, .bits = 48},
                             Format{.word = 0x4000003f0000, .type = 3, .bits = 32},
                             Format{.word = 0x901200000000, .type = 3, .bits = 16},
                             Format{.word = 0x600000001123, .type = 4, .bits = 48},
                             Format{.word = 0x6000003f0000, .type = 4, .bits = 32},
                             Format{.word = 0x700000001123, .type = 5, .bits = 48},
                             Format{.word = 0x7000003f0000, .type = 5, .bits = 32},
                             Format{.word = 0x800000001123, .type = 6, .bits = 48},
                             Format{.word = standalone_shift, .type = 6, .bits = 48},
                             Format{.word = 0x040000001123, .type = 7, .bits = 48},
                             Format{.word = 0x0400003f0000, .type = 7, .bits = 32},
                             Format{.word = 0x063e00000100, .type = 8, .bits = 48},
                             Format{.word = 0x083e00001123, .type = 9, .bits = 48},
                             Format{.word = 0x083e003f0000, .type = 9, .bits = 32},
                             Format{.word = 0x0a3e00001123, .type = 11, .bits = 48},
                             Format{.word = 0x0abe00000000, .type = 11, .bits = 16},
                             Format{.word = 0x0abf00000000, .type = 11, .bits = 16},
                             Format{.word = 0x0c0004000003, .type = 12, .bits = 48},
                             Format{.word = visa_one_instruction_do_eq, .type = 13, .bits = 48},
                             Format{.word = 0x100000004321, .type = 14, .bits = 48},
                             Format{.word = 0xa00000004321, .type = 15, .bits = 48},
                             Format{.word = 0x900801230000, .type = 15, .bits = 32},
                             Format{.word = 0x900000004321, .type = 16, .bits = 48},
                             Format{.word = 0x900443210000, .type = 16, .bits = 32},
                             Format{.word = 0x0f0100004321, .type = 17, .bits = 48},
                             Format{.word = 0x0f8143210000, .type = 17, .bits = 32},
                             Format{.word = 0x140200000001, .type = 18, .bits = 48},
                             Format{.word = 0x160000000001, .type = 19, .bits = 48},
                             Format{.word = 0x170200000000, .type = 20, .bits = 48},
                             Format{.word = 0x000000000000, .type = 21, .bits = 48},
                             Format{.word = 0x000100000000, .type = 21, .bits = 16},
                             Format{.word = 0x008000000000, .type = 22, .bits = 48},
                             Format{.word = 0x008100000000, .type = 22, .bits = 16},
                             Format{.word = 0x180500000123, .type = 25, .bits = 48},
                             Format{.word = full_rframe, .type = 25, .bits = 48},
                             Format{.word = short_rframe, .type = 25, .bits = 16}};
  for (const auto &item : cases) {
    char suffix = 'c';
    if (item.bits == full_width) { suffix = 'a'; }
    if (item.bits == wide_width) { suffix = 'b'; }
    const auto name = "type " + std::to_string(item.type) + suffix;
    verify_visa_format(item, name);
    if (item.bits == full_width) {
      const auto image = fixture::image(InstructionSet::isa, item.word);
      if (item.type == 1 || item.type == 2 || item.type == register_offset_type ||
          item.type == immediate_offset_type || item.type == 5 ||
          item.type == immediate_shift_type || item.type == 8 || item.type == 9 ||
          item.type == register_modify_type || item.type == absolute_memory_type ||
          item.type == return_type || item.type == 15 || item.type == immediate_store_type ||
          item.type == immediate_move_type || item.type == index_modify_type ||
          item.type == flush_cache_type || item.type == nop_type || item.type == idle_type ||
          item.word == full_rframe) {
        const auto semantic = Core::lower(image);
        check(!semantic.bitcode().empty() && !semantic.exports().empty(),
              "supported classic form has no semantic image");
      } else if (item.type == 12 || item.type == 13) {
        const auto classic = refusal(image);
        check(classic.reason == FaultReason::undeclared_entry &&
                  classic.instruction_bits == full_width && classic.instruction == item.word &&
                  classic.detail.starts_with(name),
              "classic DO with a missing body lost its format or fault attribution");
      } else {
        const auto classic = refusal(image);
        check(classic.reason == FaultReason::unsupported_instruction &&
                  classic.instruction_bits == full_width && classic.detail.starts_with(name),
              "classic format disagrees with its full-width VISA form");
      }
    }
  }
  constexpr std::uint64_t delayed_rts = 0x0a0004001012;
  const auto missing_slot = refusal(fixture::image(InstructionSet::visa, delayed_rts));
  check(missing_slot.reason == FaultReason::undeclared_entry &&
            missing_slot.instruction_bits == full_width &&
            missing_slot.detail.contains("undeclared slot"),
        "full-width VISA delayed return did not require its delay slots");
  const auto branch_with_dm = Core::lower(fixture::image(InstructionSet::isa, classic_branch));
  check(!branch_with_dm.bitcode().empty() && !branch_with_dm.exports().empty(),
        "classic 1100 prefix must prepare as a branch with a DM transfer");
  constexpr auto classic_relative_branch = 0xe00000001123ULL;
  const auto visa_branch = refusal(fixture::image(InstructionSet::visa, classic_relative_branch));
  check(visa_branch.reason == FaultReason::invalid_encoding,
        "ISA Type 10a PC-relative encoding was admitted to VISA");
  const auto fault = refusal(
      fixture::image(InstructionSet::isa, {compact_immediate_head, immediate_high, immediate_low}));
  check(fault.instruction_bits == full_width, "VISA marker must not shorten ISA");
}

void visa_shift_memory_encoding() {
  constexpr std::uint64_t compound_shift = 0x800000001123;
  constexpr std::uint64_t reserved_compute_bit = 1ULL << 22;
  const auto word = compound_shift | reserved_compute_bit;
  const auto fault = refusal(fixture::image(InstructionSet::visa, word));
  check(fault.reason == FaultReason::invalid_encoding && fault.address == fixture::code_address &&
            fault.instruction_bits == full_width && fault.instruction == word,
        "reserved VISA Type 6a COMPUTE bit lost its encoding fault");
}

void register_modify_encoding() {
  constexpr std::uint64_t modify_with_add = 0x0441f2001412;
  constexpr std::array<std::uint64_t, 2> padding{1ULL << 23, 1ULL << 39};
  for (const auto bit : padding) {
    const auto word = modify_with_add | bit;
    for (const auto set : {InstructionSet::isa, InstructionSet::visa}) {
      const auto fault = refusal(fixture::image(set, word));
      check(fault.reason == FaultReason::invalid_encoding && fault.instruction == word &&
                fault.address == fixture::code_address && fault.instruction_bits == full_width,
            "reserved register MODIFY bit lost its encoding fault");
    }
  }
}

void visa_register_compute_encoding() {
  constexpr std::uint64_t swap_with_add = 0x79be02801552;
  constexpr auto reserved_swap_bit = 1ULL << 32;
  constexpr std::uint64_t modify_with_add = 0x0441f2001412;
  const auto swap =
      refusal(fixture::image(InstructionSet::visa, swap_with_add | reserved_swap_bit));
  check(swap.reason == FaultReason::invalid_encoding && swap.instruction_bits == full_width &&
            swap.instruction == (swap_with_add | reserved_swap_bit) &&
            swap.address == fixture::code_address,
        "reserved VISA register swap bit lost its encoding fault");
  for (const auto word : {swap_with_add, modify_with_add}) {
    const auto truncated =
        refusal(fixture::image(InstructionSet::visa, word, fixture::Width::wide_word));
    check(truncated.reason == FaultReason::truncated_instruction &&
              truncated.instruction_bits == full_width &&
              truncated.address == fixture::code_address,
          "VISA register computation accepted a missing third parcel");
  }
}

void compact_delayed_branch_encoding() {
  constexpr std::uint64_t reserved_compute_else = 0x083e023f0000;
  const auto reserved = refusal(
      fixture::image(InstructionSet::visa, reserved_compute_else, fixture::Width::wide_word));
  check(reserved.reason == FaultReason::invalid_encoding &&
            reserved.address == fixture::code_address && reserved.instruction_bits == wide_width &&
            reserved.instruction == reserved_compute_else,
        "reserved compact computed branch bit lost its encoding fault");
  constexpr std::uint64_t delayed_branch = 0x093e143f0000;
  constexpr std::uint16_t branch_head = 0x093e;
  constexpr std::uint16_t delayed_offset = 0x143f;
  const auto missing = refusal(fixture::image(
      InstructionSet::visa, {branch_head, delayed_offset, compact_immediate_head, immediate_high}));
  check(missing.reason == FaultReason::undeclared_entry &&
            missing.address == fixture::code_address && missing.instruction_bits == wide_width &&
            missing.instruction == delayed_branch,
        "a missing VISA delay slot did not report the original branch");
}

void compact_interrupt_return_encoding() {
  constexpr std::uint64_t rti_with_lr = 0x0bbf00000000;
  constexpr auto width = fixture::Width::short_word;
  const auto fault = refusal(fixture::image(InstructionSet::visa, rti_with_lr, width));
  check(fault.reason == FaultReason::unsupported_instruction && fault.instruction == rti_with_lr &&
            fault.instruction_bits == static_cast<unsigned>(width) &&
            fault.address == fixture::code_address,
        "compact RTI incorrectly accepted the subroutine loop-reentry modifier");
}

void mixed_instruction_set_loop_encoding() {
  constexpr std::uint64_t counted_do = 0x0c0002000001;
  constexpr std::uint16_t compact_nop = 0x0001;
  auto image = fixture::image(InstructionSet::isa, counted_do);
  image.variants.front().spans.push_back({.address = next_classic_pc,
                                          .instruction_set = InstructionSet::visa,
                                          .parcels = {compact_nop}});
  const auto fault = refusal(image);
  check(fault.reason == FaultReason::invalid_encoding && fault.address == next_classic_pc &&
            fault.detail.contains("instruction set changes in a DO body"),
        "a classic DO admitted a body in a different instruction set");
}

void invalid_visa_loop_geometry() {
  constexpr std::uint64_t inside_instruction = 0x0c0002000004;
  constexpr std::uint64_t compact_immediate = 0x0f8400120000;
  auto image = fixture::image(InstructionSet::visa, inside_instruction);
  fixture::append(
      image.variants.front().spans.front(), compact_immediate, fixture::Width::wide_word);
  const auto inside = refusal(image);
  check(inside.reason == FaultReason::invalid_encoding && inside.address == fixture::code_address &&
            inside.instruction == inside_instruction,
        "VISA DO accepted an endpoint inside a two-parcel instruction");

  constexpr std::uint64_t compact_in_tail = 0x0c000200000d;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  image = fixture::image(InstructionSet::visa, compact_in_tail);
  auto &body = image.variants.front().spans.front();
  fixture::append(body, 0);
  fixture::append(body, compact_nop, fixture::Width::short_word);
  for (unsigned index = 0; index < 3; ++index) { fixture::append(body, 0); }
  const auto tail = refusal(image);
  check(tail.reason == FaultReason::invalid_encoding && tail.address == fixture::code_address + 6 &&
            tail.instruction == compact_nop && tail.instruction_bits == 16,
        "VISA DO accepted a compressed instruction among its last four words");
}

void dag_transfer_encoding() {
  constexpr std::array same_address_dag{0x52c008800000ULL,  // IF EQ I1 = DM(I1,M3).
                                        0xb33900000002ULL,  // PM(2,I9) = L9.
                                        0xa24100000002ULL}; // B1 = DM(2,I1).
  for (const auto word : same_address_dag) {
    const auto fault = refusal(fixture::image(InstructionSet::isa, word));
    check(fault.reason == FaultReason::invalid_encoding && fault.instruction == word &&
              fault.address == fixture::code_address && fault.instruction_bits == full_width,
          "an indexed transfer involving its address DAG must fail preparation");
  }
  constexpr std::uint64_t compact_same_dag = 0x960809870000; // I3 = DM(7,I3).
  const auto fault =
      refusal(fixture::image(InstructionSet::visa, compact_same_dag, fixture::Width::wide_word));
  check(fault.reason == FaultReason::invalid_encoding && fault.instruction == compact_same_dag &&
            fault.address == fixture::code_address && fault.instruction_bits == wide_width,
        "compact indexed same-DAG transfer lost its parcel width or encoding fault");
}

void immediate_store_encoding() {
  constexpr std::uint64_t store = 0x92c0765432ab;
  constexpr std::uint64_t compact = 0x92c480000000;
  constexpr unsigned first_reserved = 32;
  constexpr unsigned classic_reserved = 5;
  constexpr unsigned visa_reserved = 2;
  const auto verify =
      [](InstructionSet set, std::uint64_t opcode, fixture::Width width, unsigned reserved_count) {
        for (unsigned bit = first_reserved; bit < first_reserved + reserved_count; ++bit) {
          const auto word = opcode | (std::uint64_t{1} << bit);
          const auto fault = refusal(fixture::image(set, word, width));
          check(fault.reason == FaultReason::invalid_encoding && fault.instruction == word &&
                    fault.address == fixture::code_address &&
                    fault.instruction_bits == static_cast<std::uint8_t>(width),
                "reserved immediate-store bit lost its encoding fault");
        }
      };
  verify(InstructionSet::isa, store, fixture::Width::full_word, classic_reserved);
  verify(InstructionSet::visa, store, fixture::Width::full_word, visa_reserved);
  verify(InstructionSet::visa, compact, fixture::Width::wide_word, visa_reserved);
}

void emulator_idle_encoding() {
  constexpr auto full_word = fixture::Width::full_word;
  constexpr auto short_word = fixture::Width::short_word;
  constexpr std::uint64_t full = 0x004000000000;
  constexpr std::uint64_t compact = 0x004100000000;
  constexpr std::uint64_t reserved = std::uint64_t{1} << 33;
  const auto verify = [](InstructionSet set, std::uint64_t word, fixture::Width width) {
    const auto prepared = Core::lower(fixture::image(set, word, width));
    check(!prepared.exports().empty(), "Debug-disabled EMUIDLE was refused");
    const auto malformed = word | reserved;
    const auto fault = refusal(fixture::image(set, malformed, width));
    check(fault.instruction == malformed &&
              fault.instruction_bits == static_cast<unsigned>(width) &&
              fault.address == fixture::code_address,
          "Reserved EMUIDLE bits lost their precise preparation fault");
  };
  verify(InstructionSet::isa, full, full_word);
  verify(InstructionSet::visa, full, full_word);
  verify(InstructionSet::visa, compact, short_word);
}

void boundaries() {
  auto image = fixture::image(InstructionSet::visa,
                              {0x0001,
                               compact_immediate_head,
                               immediate_high,
                               conditional_compute_head,
                               0x0000,
                               add_operands});
  for (const auto entry : {0x100U, next_classic_pc, next_visa_pc}) {
    image.variants.front().entries = {entry};
    check(!Core::lower(image).exports().empty(), "valid VISA PC refused");
  }
  for (const auto entry : {0x102U, 0x104U, 0x105U, 0x106U}) {
    image.variants.front().entries = {entry};
    const auto fault = refusal(image);
    check(fault.reason == FaultReason::undeclared_entry && fault.address == entry,
          "entry inside instruction accepted");
  }
  for (const auto set : {InstructionSet::isa, InstructionSet::visa}) {
    image = fixture::image(set, {0, 0, 0, reserved_prefix_head, 0, 0});
    const auto fault = refusal(image);
    check(fault.reason == FaultReason::invalid_encoding, "later invalid prefix not decoded");
    check(fault.address == (set == InstructionSet::isa ? next_classic_pc : next_visa_pc),
          "wrong PC unit");
  }
  for (const auto parcels : {std::initializer_list<std::uint16_t>{0x0f01},
                             {0x0f01, immediate_high},
                             {compact_immediate_head},
                             {immediate_shift_head},
                             {immediate_shift_head, 0x0002},
                             {0x2000}}) {
    image = fixture::image(InstructionSet::visa, parcels);
    check(refusal(image).reason == FaultReason::truncated_instruction, "truncation accepted");
  }
  image = fixture::image(InstructionSet::visa, {0x0001, 0x0200});
  check(refusal(image).address == next_classic_pc, "short instruction consumed an extra parcel");
  image = fixture::image(InstructionSet::isa, {0, 0, 0}, last_pc);
  check(!Core::lower(image).bitcode().empty(), "last ISA PC refused");
  image.variants.front().spans.front().instruction_set = InstructionSet::visa;
  check(refusal(image).reason == FaultReason::invalid_image, "VISA PC range overflow accepted");
}

void declarations() {
  check(refusal({}).reason == FaultReason::invalid_image, "empty image accepted");
  auto image = fixture::image(InstructionSet::isa, fixture::immediate(1, immediate_value));
  image.variants.push_back(image.variants.front());
  check(refusal(image).reason == FaultReason::invalid_image, "duplicate variant accepted");
  image.variants.pop_back();
  auto &variant = image.variants.front();
  variant.spans.push_back(variant.spans.front());
  check(refusal(image).reason == FaultReason::invalid_image, "overlapping spans accepted");
  variant.spans.pop_back();
  variant.interrupt_vectors = {{.source = 8, .vector = next_classic_pc}};
  check(refusal(image).reason == FaultReason::undeclared_entry, "undeclared vector accepted");
  variant.interrupt_vectors = {{.source = first_invalid_interrupt_source, .vector = 0x100}};
  check(refusal(image).reason == FaultReason::invalid_image, "invalid interrupt source accepted");
  variant.interrupt_vectors.clear();
  image.transitions = {{.from_variant = 7, .address = 0x100, .to_variants = {9}}};
  check(refusal(image).reason == FaultReason::invalid_image, "unknown transition target accepted");
  for (const auto word : {0x030000000000ULL,
                          0x150000000000ULL,
                          0x00c000000000ULL,
                          0x900c00000000ULL,
                          0xd00000000000ULL}) {
    const auto fault = refusal(fixture::image(InstructionSet::visa, word));
    check(fault.reason == FaultReason::invalid_encoding, "reserved VISA form accepted");
  }
}

void transitions() {
  constexpr std::uint32_t source = 7;
  constexpr std::uint32_t destination = 8;
  constexpr std::uint32_t target = 0x400;
  auto image = fixture::image(InstructionSet::isa, std::uint64_t{0});
  auto variant = fixture::image(InstructionSet::isa, {0, 0, 0, 0, 0, 0}, target).variants.front();
  variant.id = destination;
  image.variants.push_back(variant);
  const sharc::CodeTransition edge{
      .from_variant = source, .address = target, .to_variants = {destination}};
  image.transitions = {edge};
  check(!Core::lower(image).bitcode().empty(), "declared out-of-variant entry was refused");
  image.variants.back().entries = {target + 1};
  check(refusal(image).reason == FaultReason::invalid_image,
        "resident destination without a declared entry was accepted");
  image.variants.back().entries = {target};
  image.transitions.front().to_variants.push_back(destination);
  check(refusal(image).reason == FaultReason::invalid_image, "duplicate destination was accepted");
  image.transitions = {edge, edge};
  check(refusal(image).reason == FaultReason::invalid_image, "duplicate transition was accepted");
}

void callback_bindings() {
  const auto image = fixture::image(InstructionSet::isa, std::uint64_t{0});
  sharc::CompileOptions options;
  options.callbacks = {{.role = "unknown", .symbol = "consumer"}};
  check(refusal(image, options).reason == FaultReason::invalid_image, "unknown I/O role accepted");
  options.callbacks.front() = {.role = "read", .symbol = ""};
  check(refusal(image, options).reason == FaultReason::invalid_image, "empty I/O symbol accepted");
  options.callbacks.front().symbol = "llvm.bitreverse.i32";
  check(refusal(image, options).reason == FaultReason::invalid_image,
        "reserved LLVM symbol accepted as an I/O callback");
  options.callbacks.front().symbol = "consumer_io_read";
  options.callbacks.push_back(options.callbacks.front());
  check(refusal(image, options).reason == FaultReason::invalid_image,
        "duplicate I/O role accepted");
}

void absolute_data_accesses() {
  constexpr std::uint64_t dm_read = 0x100100000321;
  constexpr std::uint64_t compact_move = 0x0f8200010000;
  constexpr std::uint64_t dm_write = 0x110200000654;
  constexpr std::uint64_t pm_read = 0x120300000765;
  constexpr std::uint64_t indexed_dm = 0xa00000000432;
  constexpr std::uint64_t classic_read = 0x100400000777;
  auto code = fixture::image(InstructionSet::visa, dm_read);
  auto &spans = code.variants.front().spans;
  fixture::append(spans.front(), compact_move, fixture::Width::wide_word);
  fixture::append(spans.front(), dm_write, fixture::Width::full_word);
  fixture::append(spans.front(), pm_read, fixture::Width::full_word);
  constexpr std::uint32_t classic_pc = 0x200;
  spans.push_back({.address = classic_pc, .instruction_set = InstructionSet::isa, .parcels = {}});
  fixture::append(spans.back(), indexed_dm, fixture::Width::full_word);
  fixture::append(spans.back(), classic_read, fixture::Width::full_word);
  const sharc::CompileOptions options{.callbacks = {}, .mode1_context = 0};
  const auto native = Core::compile(code, options);
  constexpr std::uint32_t load_address = 0x0321;
  constexpr std::uint32_t store_address = 0x0654;
  constexpr std::uint32_t store_pc = 0x0105;
  constexpr std::uint32_t classic_address = 0x0777;
  constexpr std::array expected{sharc::AbsoluteDataAccess{.variant = fixture::Program::variant_id,
                                                          .pc = fixture::code_address,
                                                          .address = load_address,
                                                          .write = false},
                                sharc::AbsoluteDataAccess{.variant = fixture::Program::variant_id,
                                                          .pc = store_pc,
                                                          .address = store_address,
                                                          .write = true},
                                sharc::AbsoluteDataAccess{.variant = fixture::Program::variant_id,
                                                          .pc = classic_pc + 1,
                                                          .address = classic_address,
                                                          .write = false}};
  check(std::ranges::equal(expected, Core::absolute_data_accesses(code)),
        "operand inspection lost a DM address, direction or mode-specific PC");
  check(std::ranges::equal(expected, native.absolute_data_accesses()),
        "bound operands lost a DM address, direction or mode-specific PC");
  spans.front().parcels.pop_back();
  fixture::throws<sharc::PreparationError>([&] { (void)Core::absolute_data_accesses(code); },
                                           "operand inspection accepted a truncated VISA form");
}

void identities() {
  constexpr std::uint64_t floating_add = 0x013e00081123;
  auto image = fixture::image(InstructionSet::isa, floating_add);
  const auto strict = Core::lower(image);
  const auto original = strict.identity();
  check(original.size() == 64 && original == Core::lower(image).identity(),
        "unstable input identity");
  const auto artifact = strict.artifact();
  check(original == Core::load(image, {}, artifact).identity(),
        "Strict floating context failed artifact load");
  sharc::CompileOptions options;
  options.mode = sharc::ExecutionMode::fast_fp32;
  check(original != Core::lower(image, options).identity(), "numerical modes share identity");
  fixture::throws<sharc::PreparationError>([&] { (void)Core::load(image, options, artifact); },
                                           "FastFP32 loaded a Strict artifact");
  options = {};
  options.callbacks = {{.role = "read", .symbol = "consumer_read"}};
  check(original != Core::lower(image, options).identity(), "callback symbol absent from identity");
  image.variants.front().layout.regions.push_back({});
  check(original != Core::lower(image).identity(), "memory layout absent from identity");
  image.variants.front().layout.regions.clear();
  image.variants.front().spans.front().parcels.back() ^= 1;
  check(original != Core::lower(image).identity(), "code contents absent from identity");
  constexpr std::uint64_t reciprocal_seed = 0x013e000c4120;
  const auto seed_image = fixture::image(InstructionSet::isa, reciprocal_seed);
  const auto seed = Core::lower(seed_image);
  check(seed.identity() == Core::load(seed_image, {}, seed.artifact()).identity(),
        "floating seed table failed artifact load");
  constexpr std::uint64_t reserved_compiler_jump = 0x180500000123;
  fixture::throws<sharc::PreparationError>(
      [&] { (void)Core::compile(fixture::image(InstructionSet::isa, reserved_compiler_jump)); },
      "compile admitted a reserved compiler transfer");
  fixture::throws<sharc::PreparationError>([&] { (void)Core::load(image, {}, {}); },
                                           "empty artifact accepted");
}

void mode1_context() {
  constexpr std::uint32_t secondary_bank = 1U << 10;
  constexpr std::uint32_t irrelevant_interrupt_enable = 1U << 12;
  constexpr std::uint64_t lshift_right = 0x023e7800ff21;
  constexpr std::uint64_t rotate_left = 0x023e78020132;
  constexpr std::uint32_t operand = 0xfedcba98;
  constexpr std::uint64_t shifted = 0x7f6e5d4c00;
  const std::array words{
      fixture::immediate(1, operand), lshift_right, rotate_left, std::uint64_t{0}};
  fixture::Program program(words);
  const sharc::CompileOptions options{.callbacks = {}, .mode1_context = secondary_bank};
  const auto specialized = Core::lower(program.code, options);
  check(specialized.exports().size() == 1 && Core::lower(program.code).exports().size() > 1,
        "specified MODE1 context did not restrict the native exports");
  const auto artifact = specialized.artifact();
  check(Core::load(program.code, options, artifact).identity() == specialized.identity(),
        "specialized artifact failed to round trip");
  fixture::throws<sharc::PreparationError>([&] { (void)Core::load(program.code, {}, artifact); },
                                           "unrestricted load admitted a specialized artifact");
  const auto native = Core::compile(program.code, options);
  Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  registers.mode1 = secondary_bank | irrelevant_interrupt_enable;
  fixture::install(core, native, registers);
  check(fixture::completed(core.run(3), 3, 3) && core.registers().pe[0].data[1][2] == shifted &&
            core.registers().pe[0].data[1][3] == (std::uint64_t{operand} << 8) &&
            core.registers().pe[0].data[0][2] == 0 && core.registers().pe[0].data[0][3] == 0,
        "scalar shift used DATAEX or the wrong register bank");
  registers = core.registers();
  registers.mode1 = irrelevant_interrupt_enable;
  core.set_registers(registers);
  const auto mismatch = core.run(1);
  check(mismatch.has_fault && mismatch.fault.reason == FaultReason::unsupported_feature &&
            mismatch.fault.address == registers.pc &&
            mismatch.fault.detail == "no prepared MODE1 context" &&
            mismatch.progress == sharc::Progress{},
        "resume ran native code prepared for a different MODE1 context");
}

void multiple_mode1_contexts() {
  constexpr std::uint32_t low_bank = 1U << 10;
  constexpr std::uint32_t high_bank = 1U << 7;
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint32_t low_value = 0x1234;
  constexpr std::uint32_t high_value = 0x5678;
  fixture::Program program(std::array{
      fixture::immediate(2, low_value), fixture::immediate(8, high_value), std::uint64_t{0}});
  const sharc::CompileOptions options{.callbacks = {},
                                      .mode1_context = 0,
                                      .mode1_contexts =
                                          std::vector{low_bank | interrupt_enable, low_bank}};
  const auto semantic = Core::lower(program.code, options);
  check(semantic.exports().size() == 2 && Core::lower(program.code).exports().size() > 2,
        "explicit MODE1 contexts were not restricted and deduplicated per entry");
  const auto artifact = semantic.artifact();
  check(Core::load(program.code, options, artifact).identity() == semantic.identity(),
        "multiple MODE1 contexts failed to round trip");
  auto reduced = options;
  reduced.mode1_contexts.reset();
  fixture::throws<sharc::PreparationError>(
      [&] { (void)Core::load(program.code, reduced, artifact); },
      "selected MODE1 contexts did not participate in the artifact identity");
  const auto native = Core::compile(program.code, options);
  for (const auto mode : {0U, low_bank | interrupt_enable}) {
    Core core(program.memory());
    sharc::Registers registers;
    registers.pc = fixture::code_address;
    registers.mode1 = mode;
    fixture::install(core, native, registers);
    const auto low = static_cast<unsigned>((mode & low_bank) != 0);
    check(fixture::completed(core.run(2), 2, 2) &&
              core.registers().pe[0].data[low][2] == (low_value << 8) &&
              core.registers().pe[0].data[0][8] == (high_value << 8),
          "selected MODE1 context did not reach the matching native entry");
    registers = core.registers();
    registers.mode1 |= high_bank;
    core.set_registers(registers);
    const auto refused = core.run(1);
    check(refused.has_fault && refused.fault.address == registers.pc &&
              refused.fault.detail == "no prepared MODE1 context" &&
              refused.progress == sharc::Progress{},
          "unlisted MODE1 context executed or lost its boundary");
  }
}
} // namespace

int main() {
  return fixture::run_test([] {
    formats();
    visa_shift_memory_encoding();
    compact_delayed_branch_encoding();
    compact_interrupt_return_encoding();
    mixed_instruction_set_loop_encoding();
    invalid_visa_loop_geometry();
    register_modify_encoding();
    visa_register_compute_encoding();
    dag_transfer_encoding();
    immediate_store_encoding();
    emulator_idle_encoding();
    boundaries();
    declarations();
    transitions();
    callback_bindings();
    absolute_data_accesses();
    identities();
    mode1_context();
    multiple_mode1_contexts();
  });
}
