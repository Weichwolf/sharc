// SPDX-License-Identifier: GPL-3.0-only
#include "jit/decode.hpp"
#include "jit/native.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

namespace sharc::detail {
namespace {
constexpr unsigned normal_bytes = memory_bytes(MemoryView::normal_word);
constexpr unsigned parcel_bytes = sizeof(std::uint16_t);
constexpr unsigned byte_bits = 8;
constexpr auto address_count = std::uint64_t{1} << 32;

bool overlaps(const RegionLayout &a, const RegionLayout &b) {
  return a.count != 0 && b.count != 0 && a.space == b.space &&
         std::uint64_t{a.first} < std::uint64_t{b.first} + b.count &&
         std::uint64_t{b.first} < std::uint64_t{a.first} + a.count;
}

std::uint64_t end_offset(const RegionLayout &layout, unsigned width) {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  if (layout.count == 0) { return layout.byte_offset; }
  if (layout.byte_offset > maximum - width || layout.byte_stride == 0 ||
      layout.count - 1 > (maximum - layout.byte_offset - width) / layout.byte_stride) {
    return maximum;
  }
  return layout.byte_offset + ((layout.count - 1) * layout.byte_stride) + width;
}

void validate_storage(const Memory &memory, const PreparedImage &image, std::uint32_t variant) {
  for (std::size_t i = 0; i < memory.regions.size(); ++i) {
    const auto &a = memory.regions[i];
    const auto a_start = reinterpret_cast<std::uintptr_t>(a.bytes.data());
    for (std::size_t j = i + 1; j < memory.regions.size(); ++j) {
      const auto &b = memory.regions[j];
      if (a.storage_id == b.storage_id) {
        refuse(FaultReason::invalid_image, image.identity, variant, 0, "duplicate storage id");
      }
      if (a.bytes.empty() || b.bytes.empty()) { continue; }
      const auto b_start = reinterpret_cast<std::uintptr_t>(b.bytes.data());
      const bool overlap = a_start <= b_start ? b_start - a_start < a.bytes.size()
                                              : a_start - b_start < b.bytes.size();
      if (overlap) {
        refuse(FaultReason::invalid_image,
               image.identity,
               variant,
               0,
               "overlapping host storage requires one canonical storage id");
      }
    }
  }
}

struct StoreSpan {
  std::uint64_t first{}, end{}, payload{};
};

bool changes_word(const CodeSpan &span, std::uint32_t pc, std::uint64_t first, StoreSpan store) {
  const auto code_bytes = memory_bytes(instruction_view(span.instruction_set));
  const auto parcel = std::size_t{pc - span.address} * (code_bytes / parcel_bytes);
  const auto end = std::min(store.end, first + code_bytes);
  for (auto offset = std::max(store.first, first); offset < end; ++offset) {
    const auto code_byte = offset - first;
    const auto index = (code_bytes - 1 - code_byte) / parcel_bytes;
    const auto shift = (code_byte % parcel_bytes) * byte_bits;
    const auto expected = static_cast<std::uint8_t>(span.parcels[parcel + index] >> shift);
    const auto actual =
        static_cast<std::uint8_t>(store.payload >> ((offset - store.first) * byte_bits));
    if (expected != actual) { return true; }
  }
  return false;
}

bool changes_layout(const CodeVariant &variant, const RegionLayout &layout, StoreSpan store) {
  const auto code_bytes = memory_bytes(layout.view);
  if (layout.byte_stride < code_bytes || store.end <= layout.byte_offset) { return false; }
  const auto offset = layout.byte_offset;
  const auto first = (std::max(store.first, offset) - offset) / layout.byte_stride;
  const auto end = std::min(layout.count, ((store.end - 1 - offset) / layout.byte_stride) + 1);
  for (auto index = first; index < end; ++index) {
    const auto pc = layout.first + static_cast<std::uint32_t>(index);
    const auto span = std::ranges::find_if(variant.spans, [pc, &layout](const CodeSpan &candidate) {
      return instruction_view(candidate.instruction_set) == layout.view &&
             pc >= candidate.address && pc - candidate.address < code_extent(candidate);
    });
    if (span != variant.spans.end() &&
        changes_word(*span, pc, offset + (index * layout.byte_stride), store)) {
      return true;
    }
  }
  return false;
}
} // namespace

bool code_storage_declared(const CodeVariant &variant) {
  for (const auto &span : variant.spans) {
    auto cursor = std::uint64_t{span.address};
    const auto end = cursor + code_extent(span);
    while (cursor < end) {
      auto next = cursor;
      for (const auto &layout : variant.layout.regions) {
        if (layout.space == MemorySpace::program &&
            layout.view == instruction_view(span.instruction_set) && layout.initialized &&
            layout.first <= cursor) {
          next = std::max(next, std::uint64_t{layout.first} + layout.count);
        }
      }
      if (next == cursor) { return false; }
      cursor = std::min(next, end);
    }
  }
  return true;
}

std::string_view complete_views_error(const Memory::Views &views) {
  const auto page = sysconf(_SC_PAGESIZE);
  if (page <= 0) { return "host page size is unavailable"; }
  const auto page_bytes = static_cast<std::size_t>(page);
  constexpr auto space_bytes = address_count * normal_bytes;
  for (std::size_t space = 0; space < views.read.size(); ++space) {
    const auto &read = views.read[space];
    const auto &write = views.write[space];
    if (read.data.empty() != write.data.empty()) {
      return "complete memory requires both read and write views";
    }
    for (const auto &view : {read, write}) {
      if (view.data.empty()) {
        if (!view.mirrored_tail.empty()) { return "a mirrored tail requires a complete view"; }
        continue;
      }
      const auto start = reinterpret_cast<std::uintptr_t>(view.data.data());
      if (start == 0 || view.data.size() != space_bytes || start % page_bytes != 0 ||
          start > std::numeric_limits<std::uintptr_t>::max() - space_bytes) {
        return "complete normal-word view requires an aligned 16 GiB reservation";
      }
      if (!view.mirrored_tail.empty() &&
          (view.mirrored_tail.size() != page_bytes ||
           reinterpret_cast<std::uintptr_t>(view.mirrored_tail.data()) != start + space_bytes)) {
        return "mirrored tail must be one host page immediately after its complete view";
      }
    }
  }
  return {};
}

void validate_memory_layout(const CodeVariant &variant, std::string_view identity) {
  if (variant.layout.journal_mixed_stores && !variant.layout.ordinary_regions) {
    refuse(FaultReason::invalid_image,
           identity,
           variant.id,
           0,
           "mixed store journals require ordinary memory regions");
  }
  const auto &regions = variant.layout.regions;
  for (std::size_t i = 0; i < regions.size(); ++i) {
    const auto &a = regions[i];
    if (memory_bytes(a.view) == 0 ||
        (a.space != MemorySpace::program && a.space != MemorySpace::data)) {
      refuse(
          FaultReason::invalid_image, identity, variant.id, a.first, "unknown memory view or bus");
    }
    if (a.write_via_io && (!variant.layout.ordinary_regions || !a.initialized || !a.writable ||
                           is_instruction_view(a.view) || a.count == 0)) {
      refuse(FaultReason::invalid_image,
             identity,
             variant.id,
             a.first,
             "write callback requires an ordinary initialized writable data view");
    }
    if (a.count > address_count - a.first) {
      refuse(FaultReason::invalid_image,
             identity,
             variant.id,
             a.first,
             "memory layout exceeds address space");
    }
    const auto view_group = [](MemoryView view) {
      return is_instruction_view(view) || view == MemoryView::packed_48 ? view
                                                                        : MemoryView::normal_word;
    };
    for (std::size_t j = i + 1; j < regions.size(); ++j) {
      const auto &b = regions[j];
      if (view_group(a.view) == view_group(b.view) && overlaps(a, b)) {
        refuse(FaultReason::invalid_image,
               identity,
               variant.id,
               a.first,
               "ambiguous memory views for the same access");
      }
    }
  }
}

std::span<void *const> direct_memory(RegisterPointers &pointers,
                                     const PreparedImage &image,
                                     std::uint32_t variant_id,
                                     const Memory &memory) {
  const auto variant = std::ranges::find(image.code.variants, variant_id, &CodeVariant::id);
  if (variant == image.code.variants.end()) {
    refuse(FaultReason::invalid_image, image.identity, variant_id, 0, "unknown memory variant");
  }
  validate_storage(memory, image, variant_id);
  if (const auto error = complete_views_error(memory.views()); !error.empty()) {
    refuse(FaultReason::invalid_image, image.identity, variant_id, 0, std::string(error));
  }
  if (variant->layout.ordinary_regions &&
      std::ranges::any_of(memory.views().read,
                          [](const auto &view) { return !view.data.empty(); })) {
    refuse(FaultReason::invalid_image,
           image.identity,
           variant_id,
           0,
           "ordinary region layout cannot bind complete views");
  }
  const auto count = variant->layout.regions.size();
  // Build each installation in the owner table. Reset all storage slots,
  // including callback-only entries left by the preceding variant.
  pointers.resize(register_pointer_count);
  pointers.resize(register_pointer_count + (count * 2));
  auto result = std::span(pointers).subspan(register_pointer_count);
  for (std::size_t i = 0; i < count; ++i) {
    const auto &layout = variant->layout.regions[i];
    if (!layout.initialized || layout.count == 0 || is_instruction_view(layout.view)) { continue; }
    const auto region =
        std::ranges::find(memory.regions, layout.storage_id, &MemoryRegion::storage_id);
    const auto width = memory_bytes(layout.view);
    if (region == memory.regions.end() || layout.byte_stride < width ||
        end_offset(layout, width) > region->bytes.size()) {
      refuse(FaultReason::invalid_image,
             image.identity,
             variant_id,
             layout.first,
             "direct storage is missing, truncated or has an invalid stride");
    }
    result[i] = region->bytes.data() + static_cast<std::size_t>(layout.byte_offset);
    if (!layout.write_via_io) { result[count + i] = result[i]; }
    const auto space = static_cast<std::size_t>(layout.space);
    if (layout.view == MemoryView::normal_word && layout.byte_stride == normal_bytes &&
        !memory.views().read[space].data.empty()) {
      const auto offset = std::uint64_t{layout.first} * normal_bytes;
      result[i] = memory.views().read[space].data.data() + offset;
      result[count + i] = memory.views().write[space].data.data() + offset;
    }
  }
  return result;
}

bool aliases_code(const CodeVariant &variant, std::size_t region) {
  if (!code_storage_declared(variant)) { return true; }
  const auto &data = variant.layout.regions[region];
  const auto data_end = end_offset(data, memory_bytes(data.view));
  return std::ranges::any_of(variant.layout.regions, [&](const auto &code) {
    return code.space == MemorySpace::program && is_instruction_view(code.view) &&
           code.initialized && code.count != 0 && code.storage_id == data.storage_id &&
           data.byte_offset < end_offset(code, memory_bytes(code.view)) &&
           code.byte_offset < data_end;
  });
}

bool changes_code(const CodeVariant &variant,
                  std::uint64_t payload,
                  MemorySpace space,
                  MemoryView view,
                  std::uint32_t address) noexcept {
  const auto &regions = variant.layout.regions;
  const auto data = std::ranges::find_if(regions, [&](const RegionLayout &layout) {
    return layout.space == space && layout.view == view && layout.initialized &&
           address >= layout.first && std::uint64_t{address} - layout.first < layout.count;
  });
  if (data == regions.end()) { return false; }
  const auto offset =
      data->byte_offset + (std::uint64_t{address - data->first} * data->byte_stride);
  const StoreSpan store{
      .first = offset, .end = offset + memory_bytes(data->view), .payload = payload};
  return std::ranges::any_of(regions, [&](const RegionLayout &code) {
    return code.space == MemorySpace::program && is_instruction_view(code.view) &&
           code.initialized && code.storage_id == data->storage_id &&
           changes_layout(variant, code, store);
  });
}
} // namespace sharc::detail

namespace sharc {
Memory Memory::complete(std::span<const MemoryRegion> regions, const Views &views) {
  if (const auto error = detail::complete_views_error(views); !error.empty()) {
    throw std::invalid_argument(std::string(error));
  }
  return {.regions = {regions.begin(), regions.end()}, .io = {}, .complete_views = views};
}
} // namespace sharc
