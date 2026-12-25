// RecompCore: StaticRecomp CPU core - SMC and chunk validation.
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/StaticRecomp/StaticRecompCore.h"
#include "Core/System.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/JitInterface.h"
#include "Common/Logging/Log.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>

#include <fmt/format.h>

namespace
{
u32 ReadGuestBE32(const u8* bytes)
{
  return (static_cast<u32>(bytes[0]) << 24) | (static_cast<u32>(bytes[1]) << 16) |
         (static_cast<u32>(bytes[2]) << 8) | bytes[3];
}

// The SDK's OSLink keeps the loaded modules in a linked list (each header's +4 is the next one)
// whose head and tail it stores in low memory.
constexpr u32 OS_MODULE_LIST_HEAD = 0x30C8;  // physical; the tail follows
constexpr u32 MAX_LISTED_MODULES = 64;
// Games that link modules without the list: a scan of RAM, at most this often.
constexpr auto REL_RAM_SCAN_INTERVAL = std::chrono::seconds(2);
}  // namespace

// Whether the REL header at physical `header_offset` is `module`; if so, where its sections run.
// Once OSLink has linked a module, its section-table field and section entries hold absolute
// addresses (Mario Kart Wii's StaticR.rel); the file holds offsets. Both are accepted.
bool StaticRecompCore::MatchRelHeader(const StaticRecompRelModule& module, u32 header_offset,
                                      std::vector<ActiveRelSection>* sections) const
{
  const u64 table_end = static_cast<u64>(header_offset) + module.section_info_offset +
                        static_cast<u64>(module.section_count) * 8;
  if (table_end > m_guest.ram_size)
    return false;
  const u8* header = m_guest.ram + header_offset;
  const u32 section_info = ReadGuestBE32(header + 0x10);
  if (ReadGuestBE32(header) != module.module_id ||
      ReadGuestBE32(header + 0x0c) != module.section_count ||
      ReadGuestBE32(header + 0x1c) != module.version ||
      (section_info != module.section_info_offset &&
       section_info != 0x80000000u + header_offset + module.section_info_offset))
  {
    return false;
  }

  std::vector<ActiveRelSection> found;
  for (u32 section_index = 0; section_index < module.num_sections; ++section_index)
  {
    const StaticRecompRelSection& section = module.sections[section_index];
    const u8* entry = header + module.section_info_offset + section.section_index * 8;
    u32 runtime_start = ReadGuestBE32(entry) & ~1u;
    const u32 runtime_size = ReadGuestBE32(entry + 4);
    if (runtime_size != section.size || runtime_start == 0)
      return false;
    if (runtime_start < module.file_size)
      runtime_start += 0x80000000u + header_offset;
    else if (runtime_start < m_guest.ram_size)
      runtime_start |= 0x80000000u;
    const u64 physical_start = static_cast<u64>(runtime_start - 0x80000000u);
    if (runtime_start < 0x80000000u || physical_start + section.size > m_guest.ram_size)
      return false;
    found.push_back({module.module_id, section.section_index, section.linked_start, runtime_start,
                     section.size});
  }
  sections->insert(sections->end(), found.begin(), found.end());
  return true;
}

void StaticRecompCore::RefreshRelSections()
{
  if (!m_module || m_module->num_rel_modules == 0 || !m_guest.ram ||
      m_guest.ram_size < OS_MODULE_LIST_HEAD + 8)
    return;

  // DolphinXR: this runs for every address no chunk covers, so it must be cheap. The modules are
  // read off the OS module list, and only when its head or tail changed: a module was linked or
  // unlinked. Code that changed in place is the chunk hashes' to catch.
  const u32 list_head = ReadGuestBE32(m_guest.ram + OS_MODULE_LIST_HEAD);
  const u32 list_tail = ReadGuestBE32(m_guest.ram + OS_MODULE_LIST_HEAD + 4);
  if (m_rel_list_seen && list_head == m_rel_list_head && list_tail == m_rel_list_tail)
    return;

  std::vector<ActiveRelSection> discovered;
  std::vector<bool> module_found(m_module->num_rel_modules, false);
  std::vector<u32> header_offsets(m_module->num_rel_modules, ~0u);
  u32 link = list_head;
  for (u32 listed = 0; link != 0 && listed < MAX_LISTED_MODULES; ++listed)
  {
    if (link < 0x80000000u || link - 0x80000000u + 0x40u > m_guest.ram_size)
      break;
    const u32 header_offset = link - 0x80000000u;
    ForEachRelModuleWithId(ReadGuestBE32(m_guest.ram + header_offset), [&](u32 module_index) {
      if (!module_found[module_index] &&
          MatchRelHeader(m_module->rel_modules[module_index], header_offset, &discovered))
      {
        module_found[module_index] = true;
        header_offsets[module_index] = header_offset;
      }
    });
    link = ReadGuestBE32(m_guest.ram + header_offset + 4);
  }

  if (std::none_of(module_found.begin(), module_found.end(), [](bool found) { return found; }))
  {
    // No listed module of ours (or no list): scan RAM for the headers, rarely, and look again at
    // the next miss rather than trusting this list.
    const auto now = std::chrono::steady_clock::now();
    if (now - m_rel_last_ram_scan < REL_RAM_SCAN_INTERVAL)
      return;
    m_rel_last_ram_scan = now;
    // One pass over RAM; a word that is one of the modules' ids is tried as their header (each
    // module takes the first match). A pass per module took seconds with Sonic Adventure DX's
    // 268 modules, on every scan until its first module was linked.
    const u32 max_id = m_rel_module_ids.empty() ? 0 : m_rel_module_ids.back().first;
    for (u32 candidate = 0; static_cast<u64>(candidate) + 0x40u <= m_guest.ram_size;
         candidate += 4)
    {
      const u32 word = ReadGuestBE32(m_guest.ram + candidate);
      if (word == 0 || word > max_id)
        continue;
      ForEachRelModuleWithId(word, [&](u32 module_index) {
        if (header_offsets[module_index] == ~0u &&
            MatchRelHeader(m_module->rel_modules[module_index], candidate, &discovered))
        {
          header_offsets[module_index] = candidate;
        }
      });
    }
  }
  else
  {
    m_rel_list_seen = true;
    m_rel_list_head = list_head;
    m_rel_list_tail = list_tail;
  }
  if (m_rel_movable)
  {
    UpdateRelBases(header_offsets);
    if (m_rel_bases_incomplete && ++m_rel_incomplete_rereads <= 4096)
      m_rel_list_seen = false;  // read the list again next time, even unchanged
  }

  const bool changed = discovered.size() != m_active_rel_sections.size() ||
                       !std::equal(discovered.begin(), discovered.end(),
                                   m_active_rel_sections.begin(),
                                   [](const ActiveRelSection& left, const ActiveRelSection& right) {
                                     return left.module_id == right.module_id &&
                                            left.section_index == right.section_index &&
                                            left.linked_start == right.linked_start &&
                                            left.runtime_start == right.runtime_start &&
                                            left.size == right.size;
                                   });
  if (!changed)
    return;
  m_active_rel_sections = std::move(discovered);
  ++m_rel_mapping_generation;
  const bool was_translating = m_rel_translation;
  m_rel_translation = std::any_of(
      m_active_rel_sections.begin(), m_active_rel_sections.end(),
      [](const ActiveRelSection& section) { return section.runtime_start != section.linked_start; });
  if (m_rel_translation != was_translating)
    UpdateModuleDirectCalls();
  for (const ActiveRelSection& section : m_active_rel_sections)
  {
    NOTICE_LOG_FMT(POWERPC,
                   "StaticRecomp: REL {} section {} runs at {:08x} (recompiled at {:08x}), {:#x} bytes",
                   section.module_id, section.section_index, section.runtime_start,
                   section.linked_start, section.size);
  }
  for (u32 i = 0; i < m_chunk_rel_sections.size(); ++i)
  {
    if (m_chunk_rel_sections[i] < 0)
      continue;
    if (m_chunk_state[i] == CHUNK_FAILED && m_failed_chunks != 0)
      --m_failed_chunks;
    m_chunk_state[i] = CHUNK_UNVERIFIED;
    m_effective_chunk_hashes[i] = m_module->chunk_hashes[i];
  }
}

// Each section slot's run-time start, from the headers of the modules found linked (0 for the
// others): what the code of RELs compiled at canonical addresses reads. A linked header's section
// table holds absolute addresses (bss included: OSLink writes where it put it); an unlinked one,
// offsets into the module.
void StaticRecompCore::UpdateRelBases(const std::vector<u32>& header_offsets)
{
  // Slots are numbered module after module, each module's section_count of them, in the
  // descriptor's order (rel_link.py's): a module's slots are its own even when another module
  // shares its id (Sonic Adventure 2 Battle's Chao modules).
  const u8* ram = m_guest.ram;
  u32 first_slot = 0;
  bool incomplete = false;
  for (u32 module_index = 0; module_index < m_module->num_rel_modules; ++module_index)
  {
    const StaticRecompRelModule& module = m_module->rel_modules[module_index];
    const u32 header_offset = header_offsets[module_index];
    for (u32 section = 0; section < module.section_count; ++section)
    {
      const u32 slot = first_slot + section;
      if (slot >= m_rel_layout->num_slots)
        return;
      const StaticRecompRelSlot& info = m_rel_layout->rel_slots[slot];
      u32 base = 0;
      const u64 entry = static_cast<u64>(header_offset) + module.section_info_offset +
                        static_cast<u64>(section) * 8u;
      if (info.module_id != 0 && header_offset != ~0u && entry + 8u <= m_guest.ram_size)
      {
        base = ReadGuestBE32(ram + entry) & ~1u;
        if (base != 0 && base < module.file_size)
          base += 0x80000000u + header_offset;
        else if (base != 0 && base < m_guest.ram_size)
          base |= 0x80000000u;
        incomplete = incomplete || base == 0;
      }
      if (m_rel_layout->bases[slot] != base)
      {
        if (base != 0)
        {
          NOTICE_LOG_FMT(POWERPC, "StaticRecomp: REL {} section {} at {:08x}", module.module_id,
                         section, base);
        }
        m_rel_layout->bases[slot] = base;
      }
    }
    first_slot += module.section_count;
  }
  if (incomplete != m_rel_bases_incomplete)
  {
    m_rel_bases_incomplete = incomplete;
    if (!incomplete)
      m_rel_incomplete_rereads = 0;
  }
}

void StaticRecompCore::MaybeDumpRel(u32 pc)
{
  if (m_rel_dump_pcs.empty() ||
      std::find(m_rel_dump_pcs.begin(), m_rel_dump_pcs.end(), pc) == m_rel_dump_pcs.end())
    return;
  auto& memory = m_system.GetMemory();
  const u8* ram = memory.GetRAM();
  const u32 ram_size = memory.GetRamSizeReal();
  const u32 header_address = m_system.GetPPCState().gpr[3];
  const u32 header = header_address & 0x01FFFFFFu;
  if ((header_address >> 28) != 0x8 || header + 0x4Cu > ram_size)
    return;
  const auto read32 = [&](u32 offset) { return ReadGuestBE32(ram + header + offset); };

  // The module's extent before linking, where every offset is from its header: the section table,
  // the sections stored in it, the import table and the relocation lists it points at.
  const u32 id = read32(0x00);
  const u32 section_count = read32(0x0C);
  const u32 section_info = read32(0x10);
  const u32 import_offset = read32(0x28);
  const u32 import_size = read32(0x2C);
  if (id == 0 || section_count == 0 || section_count > 64 || section_info >= 0x01000000u ||
      import_offset >= 0x01000000u || import_size >= 0x00100000u)
  {
    WARN_LOG_FMT(POWERPC, "StaticRecomp: no unlinked module at {:08x} (pc {:08x})", header_address,
                 pc);
    return;
  }
  u64 end = static_cast<u64>(section_info) + section_count * 8u;
  for (u32 i = 0; i < section_count && header + section_info + i * 8u + 8u <= ram_size; ++i)
  {
    const u32 offset = read32(section_info + i * 8u) & ~1u;
    const u32 size = read32(section_info + i * 8u + 4u);
    if (offset != 0)
      end = std::max<u64>(end, static_cast<u64>(offset) + size);
  }
  end = std::max<u64>(end, static_cast<u64>(import_offset) + import_size);
  for (u32 i = 0; i < import_size / 8u && header + import_offset + i * 8u + 8u <= ram_size; ++i)
  {
    // Each import's relocations run to an R_DOLPHIN_END entry (type 203).
    u32 entry = read32(import_offset + i * 8u + 4u);
    while (header + static_cast<u64>(entry) + 8u <= ram_size && entry < 0x01000000u)
    {
      const u8 type = ram[header + entry + 2u];
      entry += 8u;
      if (type == 203)
        break;
    }
    end = std::max<u64>(end, entry);
  }
  if (header + end > ram_size)
    return;
  if (!m_rel_dumped_ids.insert(id).second)
    return;

  const std::string path = fmt::format("{}/rel_{}.rel", m_rel_dump_dir, id);
  if (std::FILE* file = std::fopen(path.c_str(), "wb"))
  {
    std::fwrite(ram + header, 1, static_cast<size_t>(end), file);
    std::fclose(file);
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: module {} ({:#x} bytes at {:08x}) written to {}", id,
                   end, header_address, path);
    std::fprintf(stderr, "[staticrecomp] module %u (%llu bytes) written to %s\n", id,
                 static_cast<unsigned long long>(end), path.c_str());
  }
}

bool StaticRecompCore::ResolveNativeAddress(u32 runtime_address, u32* linked_address,
                                            u32* rel_section_index)
{
  const auto resolve_active = [&]() {
    for (u32 i = 0; i < m_active_rel_sections.size(); ++i)
    {
      const ActiveRelSection& section = m_active_rel_sections[i];
      if (runtime_address >= section.runtime_start &&
          static_cast<u64>(runtime_address) < static_cast<u64>(section.runtime_start) + section.size)
      {
        *linked_address = section.linked_start + (runtime_address - section.runtime_start);
        if (rel_section_index)
          *rel_section_index = i;
        return true;
      }
    }
    return false;
  };
  // DolphinXR: main.dol's chunks first (one table read: most dispatches are there), then the
  // RELs'. A REL's run-time code is in the arena, never inside main.dol's text.
  const int direct_index = GetAddressLookupIndex(runtime_address);
  if (direct_index >= 0 && direct_index < static_cast<int>(m_chunk_lookup_table.size()))
  {
    const int chunk = m_chunk_lookup_table[direct_index];
    if (chunk >= 0 && m_chunk_rel_sections[chunk] < 0)
    {
      *linked_address = runtime_address;
      if (rel_section_index)
        *rel_section_index = 0xffffffffu;
      return true;
    }
  }
  if (resolve_active())
    return true;
  RefreshRelSections();
  return resolve_active();
}

bool StaticRecompCore::ResolveRuntimeAddress(u32 linked_address, u32* runtime_address) const
{
  for (const ActiveRelSection& section : m_active_rel_sections)
  {
    if (linked_address >= section.linked_start &&
        static_cast<u64>(linked_address) < static_cast<u64>(section.linked_start) + section.size)
    {
      *runtime_address = section.runtime_start + (linked_address - section.linked_start);
      return true;
    }
  }
  *runtime_address = linked_address;
  return true;
}

u32 StaticRecompCore::TranslateRelAddress(u32 linked_address)
{
  // RELs compiled at canonical addresses hand out run-time addresses only.
  if (!m_rel_translation || m_rel_movable)
    return linked_address;
  u32 runtime_address = linked_address;
  ResolveRuntimeAddress(linked_address, &runtime_address);
  return runtime_address;
}

int StaticRecompCore::GetAddressLookupIndex(u32 address) const
{
  if (address >= 0x80000000u && address < 0x80000000u + m_lookup_ram_size)
    return static_cast<int>((address - 0x80000000u) >> 2);
  if (address >= 0x90000000u && address < 0x90000000u + m_lookup_exram_size)
    return static_cast<int>((m_lookup_ram_size >> 2) + ((address - 0x90000000u) >> 2));
  if (address - m_lookup_canon_start < m_lookup_canon_size)
  {
    return static_cast<int>((m_lookup_ram_size >> 2) + (m_lookup_exram_size >> 2) +
                            ((address - m_lookup_canon_start) >> 2));
  }
  return -1;
}

void StaticRecompCore::InitLookupTable(u32 ram_size, u32 exram_size)
{
  if (m_lookup_ram_size == ram_size && m_lookup_exram_size == exram_size)
    return;

  m_lookup_ram_size = ram_size;
  m_lookup_exram_size = exram_size;

  if (!m_module)
  {
    m_chunk_lookup_table.clear();
    return;
  }

  u32 total_instructions = (ram_size + exram_size + m_lookup_canon_size) >> 2;
  m_chunk_lookup_table.assign(total_instructions, -1);

  for (u32 i = 0; i < m_module->num_chunk_ranges; ++i)
  {
    const auto& chunk = m_module->chunk_ranges[i];
    // From the chunk's start, its length (its end may be just past its region: the last chunk
    // of MEM1, or of the canonical REL code).
    const int start_idx = GetAddressLookupIndex(chunk.start);
    if (start_idx >= 0 && GetAddressLookupIndex(chunk.end - 4u) >= start_idx)
    {
      const u64 end_idx = std::min<u64>(static_cast<u64>(start_idx) + ((chunk.end - chunk.start) >> 2),
                                        m_chunk_lookup_table.size());
      for (u64 idx = static_cast<u64>(start_idx); idx < end_idx; ++idx)
        m_chunk_lookup_table[idx] = static_cast<int>(i);
    }
  }
}

int StaticRecompCore::ChunkIndexOf(u32 address)
{
  if (!m_module_active || m_chunk_lookup_table.empty())
    return -1;

  u32 linked_address = address;
  // A DOL-only module has no runtime-to-linked REL translation to perform.
  // Avoid the resolver on this per-block hot path while retaining the exact
  // existing path for modules that declare relocatable sections.
  if (m_module->num_rel_modules != 0 && m_rel_translation &&
      !ResolveNativeAddress(address, &linked_address, nullptr))
    return -1;
  int idx = GetAddressLookupIndex(linked_address);
  if (idx < 0 || idx >= static_cast<int>(m_chunk_lookup_table.size()))
    return -1;

  return m_chunk_lookup_table[idx];
}

bool StaticRecompCore::FastDispatchableAt(u32 address)
{
  if (IsForcedFallbackAddress(address))
    return false;
  const int index = ChunkIndexOf(address);
  return index >= 0 && m_chunk_state[index] == CHUNK_VERIFIED;
}

bool StaticRecompCore::DispatchableAt(u32 address)
{
  if (IsForcedFallbackAddress(address))
    return false;
  const int index = ChunkIndexOf(address);
  if (index < 0)
    return false;
  if (m_chunk_state[index] == CHUNK_UNVERIFIED)
  {
    // A module chunk about to run for the first time since its module was linked: its bases
    // must all be known by now (OSLink has returned).
    if (m_rel_bases_incomplete && m_chunk_rel_sections[index] >= 0)
      RefreshRelSections();
    VerifyChunk(static_cast<u32>(index));
  }
  return m_chunk_state[index] == CHUNK_VERIFIED;
}

bool StaticRecompCore::IsForcedFallbackAddress(u32 address) const
{
  for (const StaticRecompRange& range : m_forced_fallback_ranges)
  {
    if (address >= range.start && address < range.end)
      return true;
  }
  return false;
}

bool StaticRecompCore::ChunkContainsHostCall(u32 index) const
{
  if (!m_module_source.host_call_contains || index >= m_chunk_host_call_state.size())
    return false;

  u8& state = m_chunk_host_call_state[index];
  if (state != 0)
    return state == 2;

  const auto& chunk = m_module->chunk_ranges[index];
  bool found = false;
  if (m_module_source.host_call_range_contains)
  {
    found = m_module_source.host_call_range_contains(
        chunk.start, chunk.end, m_module_source.host_call_user);
  }
  else
  {
    for (u32 address = chunk.start; address < chunk.end; address += 4)
    {
      if (IsHostCallAddress(address))
      {
        found = true;
        break;
      }
    }
  }
  state = found ? 2 : 1;
  if (found)
    std::fprintf(stderr, "[staticrecomp] mod fallback: chunk [0x%08X,0x%08X)\n", chunk.start,
                 chunk.end);
  return found;
}

void StaticRecompCore::VerifyChunk(u32 index)
{
  const auto& chunk = m_module->chunk_ranges[index];
  auto& memory = m_system.GetMemory();
  const u32 ram_size = memory.GetRamSizeReal();
  u32 runtime_start = chunk.start;
  ResolveRuntimeAddress(chunk.start, &runtime_start);
  const u32 offset = runtime_start - 0x80000000u;
  const u32 length = chunk.end - chunk.start;
  ++m_verifications;

  if (runtime_start < 0x80000000u || offset >= ram_size || length > ram_size - offset)
  {
    m_chunk_state[index] = CHUNK_FAILED;
    ++m_failed_chunks;
    ERROR_LOG_FMT(POWERPC, "StaticRecomp: chunk [0x{:08X},0x{:08X}) outside guest RAM",
                  chunk.start, chunk.end);
    return;
  }

  // FNV-1a 64, matching gen_module_tables.py. A canonical-address REL's chunk leaves out (as
  // zero) the words OSLink rewrote for where it linked the module.
  const u8* bytes = memory.GetRAM() + offset;
  u64 hash = 0xCBF29CE484222325ull;
  const u32* mask = nullptr;
  const u32* mask_end = nullptr;
  if (m_rel_layout)
  {
    mask = m_rel_layout->mask_words + m_rel_layout->chunk_mask_first[index];
    mask_end = m_rel_layout->mask_words + m_rel_layout->chunk_mask_first[index + 1];
  }
  for (u32 i = 0; i < length; ++i)
  {
    u8 byte = bytes[i];
    if (mask != mask_end)
    {
      const u32 word = chunk.start + (i & ~3u);
      while (mask != mask_end && *mask < word)
        ++mask;
      if (mask != mask_end && *mask == word)
        byte = 0;
    }
    hash ^= byte;
    hash *= 0x100000001B3ull;
  }

  if (m_effective_chunk_hashes[index] == 0)
    m_effective_chunk_hashes[index] = hash;

  if (hash == m_effective_chunk_hashes[index])
  {
    m_chunk_state[index] = CHUNK_VERIFIED;
  }
  else
  {
    m_chunk_state[index] = CHUNK_FAILED;
    ++m_failed_chunks;
    std::fprintf(stderr,
                 "[staticrecomp] SMC: chunk [0x%08X,0x%08X) hash mismatch; interpreter until "
                 "next invalidation (%u failed)\n",
                 chunk.start, chunk.end, m_failed_chunks);
    WARN_LOG_FMT(POWERPC,
                 "StaticRecomp: chunk [0x{:08X},0x{:08X}) failed verification (guest code "
                 "differs from module); interpreter until next invalidation",
                 chunk.start, chunk.end);
  }
}

void StaticRecompCore::OnICacheInvalidate(u32 address, u32 length)
{
  if (m_fallback_jit)
  {
    m_fallback_jit->GetBlockCache()->InvalidateICache(address, length, false);
  }

  if (!m_module_active || length == 0)
    return;
  const u32 last = address + (length - 1u);
  if (m_rel_movable)
  {
    // OSLink rewrites a module's code, then invalidates it: see that module first. Every REL
    // section the range touches resets its chunks, at their canonical addresses; main.dol's
    // chunks are where they run.
    RefreshRelSections();
    for (const ActiveRelSection& section : m_active_rel_sections)
    {
      const u32 section_last = section.runtime_start + (section.size - 1u);
      if (last < section.runtime_start || address > section_last)
        continue;
      const u32 first = std::max(address, section.runtime_start);
      const u32 end = std::min(last, section_last);
      ResetChunks(section.linked_start + (first - section.runtime_start),
                  section.linked_start + (end - section.runtime_start));
    }
    ResetChunks(address, last);
    return;
  }
  if (m_rel_translation)
  {
    u32 linked_address = address;
    ResolveNativeAddress(address, &linked_address, nullptr);
    ResetChunks(linked_address, linked_address + (length - 1u));
    return;
  }
  ResetChunks(address, last);
}

void StaticRecompCore::ResetChunks(u32 address, u32 last)
{
  // Binary search to find the first chunk index that could possibly overlap (chunk.end > address)
  u32 lo = 0;
  u32 hi = m_module->num_chunk_ranges;
  while (lo < hi)
  {
    const u32 mid = lo + (hi - lo) / 2;
    if (m_module->chunk_ranges[mid].end <= address)
      lo = mid + 1;
    else
      hi = mid;
  }

  for (u32 i = lo; i < m_module->num_chunk_ranges; ++i)
  {
    const auto& chunk = m_module->chunk_ranges[i];
    if (chunk.start > last)
      break;

    if (m_chunk_state[i] != CHUNK_UNVERIFIED)
    {
      if (m_chunk_state[i] == CHUNK_FAILED)
        --m_failed_chunks;
      m_chunk_state[i] = CHUNK_UNVERIFIED;
      ++m_reverify_events;
    }
  }
}
