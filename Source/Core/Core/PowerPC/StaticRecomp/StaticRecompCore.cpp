// RecompCore: StaticRecomp CPU core.
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/StaticRecomp/StaticRecompCore.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sstream>
#include <vector>

#ifdef ANDROID
#include <sys/stat.h>
#endif

#include <fmt/format.h>

#include "Common/CPUDetect.h"
#include "Common/Config/Config.h"
#include "Common/DynamicLibrary.h"
#include "Common/FileUtil.h"
#include "Common/GekkoDisassembler.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/StaticRecompSettings.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompLockstep.h"
#include "Core/System.h"
#include "DiscIO/DiscUtils.h"
#include "DiscIO/Volume.h"

StaticRecompCore* g_static_recomp_core = nullptr;

u32 StaticRecompShouldYieldAt(u32 address)
{
  return g_static_recomp_core && g_static_recomp_core->ShouldYieldAt(address);
}

namespace
{
bool RangesAreSorted(const StaticRecompRange* ranges, u32 count)
{
  if (!ranges || count == 0)
    return false;
  for (u32 i = 0; i < count; ++i)
  {
    if (ranges[i].start >= ranges[i].end ||
        (i != 0 && ranges[i - 1].end > ranges[i].start))
      return false;
  }
  return true;
}

bool AddressIsCovered(const StaticRecompRange* ranges, u32 count, u32 address)
{
  for (u32 i = 0; i < count; ++i)
  {
    if (address >= ranges[i].start && address < ranges[i].end)
      return true;
  }
  return false;
}

bool ChunksTileCode(const StaticRecompModuleDesc& desc)
{
  if (!RangesAreSorted(desc.chunk_ranges, desc.num_chunk_ranges) || !desc.chunk_hashes)
    return false;
  u32 chunk = 0;
  for (u32 code = 0; code < desc.num_code_ranges; ++code)
  {
    u32 cursor = desc.code_ranges[code].start;
    while (chunk < desc.num_chunk_ranges && desc.chunk_ranges[chunk].start < desc.code_ranges[code].end)
    {
      if (desc.chunk_ranges[chunk].start != cursor ||
          desc.chunk_ranges[chunk].end > desc.code_ranges[code].end)
        return false;
      cursor = desc.chunk_ranges[chunk++].end;
    }
    if (cursor != desc.code_ranges[code].end)
      return false;
  }
  return chunk == desc.num_chunk_ranges;
}

bool RelModulesValid(const StaticRecompModuleDesc& desc)
{
  if (desc.num_rel_modules == 0)
    return desc.rel_modules == nullptr;
  if (!desc.rel_modules)
    return false;
  for (u32 i = 0; i < desc.num_rel_modules; ++i)
  {
    // DolphinXR: a module may have no code to compile (Sonic Adventure DX's model and motion
    // modules); with movable RELs it is still listed, for the slots of the data it holds.
    const StaticRecompRelModule& module = desc.rel_modules[i];
    if (module.module_id == 0 || module.section_count == 0 ||
        module.section_info_offset < 0x40 || module.file_size < 0x40 ||
        (module.num_sections != 0 && !module.sections))
      return false;
    for (u32 j = 0; j < module.num_sections; ++j)
    {
      const StaticRecompRelSection& section = module.sections[j];
      const u64 end = static_cast<u64>(section.linked_start) + section.size;
      if (section.module_id != module.module_id || section.section_index >= module.section_count ||
          section.size == 0 || end > 0x100000000ull ||
          !AddressIsCovered(desc.code_ranges, desc.num_code_ranges, section.linked_start) ||
          !AddressIsCovered(desc.code_ranges, desc.num_code_ranges, static_cast<u32>(end - 1)))
        return false;
    }
  }
  return true;
}

// Why this processor cannot run a module's code; empty when it can. Modules are built for
// x86-64-v3 (module-template's MODULE_X86_ARCH).
std::string ProcessorProblem()
{
#ifdef _M_X86_64
  if (!cpu_info.bFMA || !cpu_info.bBMI2 || !cpu_info.bMOVBE)
    return "this processor lacks AVX2 and FMA";
#endif
  return {};
}

// Why the core cannot use a module for a game; empty when it can.
std::string DescriptorProblem(const StaticRecompModuleDesc* desc, const std::string& game_id)
{
  if (!desc)
    return "missing or null " STATICRECOMP_GET_MODULE_SYMBOL;
  if (desc->abi_version != STATICRECOMP_ABI_VERSION)
    return fmt::format("abi_version {} != {}", desc->abi_version, STATICRECOMP_ABI_VERSION);
  // Version 5 only added to the end of the state that version 4 modules know.
  const bool is_v4 = desc->cpu_abi_version == 4;
  if (!is_v4 && desc->cpu_abi_version != GXRUNTIME_CPU_ABI_VERSION)
  {
    return fmt::format("cpu_abi_version {} != {}", desc->cpu_abi_version,
                       GXRUNTIME_CPU_ABI_VERSION);
  }
  const u32 state_size = is_v4 ? GXRUNTIME_CPU_STATE_SIZE_V4 : u32(sizeof(CPUState));
  if (desc->cpu_state_size != state_size)
  {
    return fmt::format("cpu_state_size {} != sizeof(CPUState) {}", desc->cpu_state_size,
                       state_size);
  }
  if (!desc->dispatch || !desc->code_ranges || desc->num_code_ranges == 0)
    return "no dispatch entry or empty code ranges";
  if (!std::memchr(desc->game_id, '\0', sizeof(desc->game_id)) || desc->game_id[0] == '\0')
    return "invalid game_id";
  if (!RangesAreSorted(desc->code_ranges, desc->num_code_ranges))
    return "malformed or overlapping code ranges";
  if (desc->num_smc_ranges != 0 && !RangesAreSorted(desc->smc_ranges, desc->num_smc_ranges))
    return "malformed or overlapping SMC ranges";
  if (!desc->chunk_ranges || desc->num_chunk_ranges == 0 || !desc->chunk_hashes)
    return "no chunk ranges/hashes (required for the SMC guard)";
  if (!ChunksTileCode(*desc))
    return "chunk ranges do not exactly tile code ranges";
  if (!RelModulesValid(*desc))
    return "malformed REL module metadata";
  if (!AddressIsCovered(desc->code_ranges, desc->num_code_ranges, desc->entry_point))
    return "entry point is not covered by the module";
  if (!game_id.empty() && game_id != desc->game_id)
    return fmt::format("module game_id '{}' != running game '{}'", desc->game_id, game_id);
  return {};
}

// Whether the disc's executable is the one the module was built from. Another revision of a game
// has the same ID: hardly any of its code would pass the checks made as it runs, and the whole game
// would be left to the interpreter. Half of the code is enough, as the game may be patched.
bool MatchesExecutable(const StaticRecompModuleDesc& desc, const DiscIO::Volume& volume)
{
  const DiscIO::Partition partition = volume.GetGamePartition();
  const std::optional<u64> offset = DiscIO::GetBootDOLOffset(volume, partition);
  const std::optional<u32> size =
      offset ? DiscIO::GetBootDOLSize(volume, partition, *offset) : std::nullopt;
  if (!size || *size < 0x100)
    return true;
  std::vector<u8> dol(*size);
  if (!volume.Read(*offset, dol.size(), dol.data(), partition))
    return true;

  // The DOL header: 18 sections' file offsets, addresses and sizes.
  const auto find = [&dol](u32 start, u32 end) -> const u8* {
    for (u32 i = 0; i < 18; ++i)
    {
      const u32 section_offset = Common::swap32(&dol[i * 4]);
      const u32 address = Common::swap32(&dol[0x48 + i * 4]);
      const u32 section_size = Common::swap32(&dol[0x90 + i * 4]);
      if (section_size != 0 && start >= address && end - address <= section_size &&
          u64{section_offset} + section_size <= dol.size())
      {
        return &dol[section_offset + (start - address)];
      }
    }
    return nullptr;
  };

  u32 compared = 0;
  u32 matched = 0;
  const u32 step = std::max(1u, desc.num_chunk_ranges / 256);
  for (u32 i = 0; i < desc.num_chunk_ranges; i += step)
  {
    const StaticRecompRange& chunk = desc.chunk_ranges[i];
    // Chunks of the game's other modules are not in its executable.
    const u8* const code = find(chunk.start, chunk.end);
    if (!code)
      continue;
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 byte = 0; byte < chunk.end - chunk.start; ++byte)
      hash = (hash ^ code[byte]) * 0x100000001B3ull;
    ++compared;
    if (hash == desc.chunk_hashes[i])
      ++matched;
  }
  return matched * 2 >= compared;
}
}  // namespace

std::string CheckStaticRecompModule(const std::string& path, const std::string& game_id,
                                    const DiscIO::Volume* volume)
{
  if (std::string problem = ProcessorProblem(); !problem.empty())
    return problem;
  Common::DynamicLibrary library;
  if (!library.Open(path.c_str()))
    return "the file could not be loaded";
  const auto get_module = reinterpret_cast<StaticRecompGetModuleFn>(
      library.GetSymbolAddress(STATICRECOMP_GET_MODULE_SYMBOL));
  const StaticRecompModuleDesc* const desc = get_module ? get_module() : nullptr;
  if (std::string problem = DescriptorProblem(desc, game_id); !problem.empty())
    return problem;
  if (volume && !MatchesExecutable(*desc, *volume))
    return "it was built from another version of the game";
  if (library.GetSymbolAddress(STATICRECOMP_GET_FAST_CODE_SYMBOL) && Config::Get(Config::MAIN_FPRF))
  {
    return "this game's settings (FPRF) need a module of plain code";
  }
  return {};
}

bool StaticRecompCore::IsModuleActive() const
{
  return m_module_active;
}

bool StaticRecompCore::IsHostCallAddress(u32 address) const
{
  if (!m_module_source.host_call_contains)
    return false;
  if (m_module_source.host_call_contains(address, m_module_source.host_call_user))
    return true;
  return address < m_guest.ram_size &&
         m_module_source.host_call_contains(address | 0x80000000u,
                                            m_module_source.host_call_user);
}

bool StaticRecompCore::ShouldYieldAt(u32 address)
{
  if (m_host_call_passthrough && m_host_call_passthrough_pc == address)
  {
    m_host_call_passthrough = false;
    return false;
  }
  if (m_module_active && DispatchableAt(address))
    return true;
  return IsHostCallAddress(address);
}

StaticRecompCore::StaticRecompCore(Core::System& system, StaticRecompModuleSource module_source)
    : JitBase(system), m_module_source(std::move(module_source))
{
}

StaticRecompCore::~StaticRecompCore() = default;

void StaticRecompCore::Init()
{
  g_static_recomp_core = this;
  RefreshConfig();
  m_collect_dispatch_samples = std::getenv("STATICRECOMP_DISPATCH_SAMPLES") != nullptr;
  if (const char* dump_dir = std::getenv("STATICRECOMP_REL_DUMP_DIR"); dump_dir && *dump_dir)
  {
    m_rel_dump_dir = dump_dir;
    const char* dump_pcs = std::getenv("STATICRECOMP_REL_DUMP_PCS");
    std::istringstream pcs(dump_pcs ? dump_pcs : "");
    std::string pc_text;
    while (std::getline(pcs, pc_text, ','))
    {
      u32 pc = 0;
      if (std::sscanf(pc_text.c_str(), "%x", &pc) == 1 && pc != 0)
      {
        m_rel_dump_pcs.push_back(pc);
        m_forced_fallback_ranges.push_back({pc, pc + 4});
      }
    }
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: dumping modules linked at {} pc(s) to {}",
                   m_rel_dump_pcs.size(), m_rel_dump_dir);
  }
  const char* fallback_override = std::getenv("STATICRECOMP_FALLBACK_RANGES");
  std::istringstream fallback_ranges(fallback_override ? fallback_override :
                                                         Config::Get(Config::MAIN_STATICRECOMP_FALLBACK_RANGES));
  std::string fallback_range;
  while (std::getline(fallback_ranges, fallback_range, ','))
  {
    StaticRecompRange range{};
    if (std::sscanf(fallback_range.c_str(), "%x-%x", &range.start, &range.end) == 2 &&
        range.start < range.end)
      m_forced_fallback_ranges.push_back(range);
  }
  jo.enableBlocklink = false;
  jo.fastmem = false;
  jo.fastmem_arena = false;

  m_block_cache.Init();

  m_guest = CPUState{};
  m_guest.external_read = HookExternalRead;
  m_guest.external_write = HookExternalWrite;
  m_guest.external_read32 = HookExternalRead32;
  m_guest.external_write32 = HookExternalWrite32;
  m_guest.external_pointer = HookExternalPointer;
  m_guest.spr_read = HookSPRRead;
  m_guest.spr_write = HookSPRWrite;
  m_guest.cache_control = HookCacheControl;
  m_guest.instruction_fallback = HookInstructionFallback;
  m_guest.host_call = m_module_source.host_call ? HookHostCall : nullptr;
  m_guest.external_user_data = this;

  std::fprintf(stderr, "[staticrecomp] core init\n");
  if (const char* stats = std::getenv("STATICRECOMP_FALLBACK_STATS"); stats && *stats == '1')
  {
    m_fallback_stats = true;
    m_stats_init_time = std::chrono::steady_clock::now();
  }
  LoadModule();
  m_idle_pc = Config::Get(Config::MAIN_STATICRECOMP_IDLE_PC);
  // On unless a game's settings turn it off, or STATICRECOMP_NO_IDLE_SKIP=1 (comparisons).
  m_busy_wait_skipping = Config::Get(Config::MAIN_STATICRECOMP_IDLE_SKIP);
  if (const char* no_idle = std::getenv("STATICRECOMP_NO_IDLE_SKIP"); no_idle && *no_idle == '1')
    m_busy_wait_skipping = false;
  if (!m_busy_wait_skipping)
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: busy-wait loop skipping is off");
  m_lockstep_verifier = std::make_unique<StaticRecompLockstep::StaticRecompLockstepVerifier>(*this);
  m_lockstep_verifier->Init();

  InitFastCode();
  UpdateModuleDirectCalls();

  // DolphinXR: no fallback JIT on any platform. visionOS forbids runtime code generation, and
  // running the same module + interpreter contract on desktop keeps Mac testing representative of
  // the headset. (The upstream fallback JIT also needs yield hooks in the JIT dispatchers, which
  // are not ported.) m_fallback_jit stays null; every use of it is null-checked.
}

// DolphinXR: a module built with DolRecomp --direct-calls calls other chunks directly, but only
// chunks whose state (m_chunk_state, which never reallocates after LoadModule) says verified.
// Not with lockstep, forced fallback ranges or host calls: they need every chunk entry here. Nor
// while a REL runs away from where it was recompiled: generated code calls chunks by their linked
// addresses, and only the dispatcher translates. (RELs compiled at canonical addresses compute
// their run-time addresses themselves: direct calls stay on for them.)
void StaticRecompCore::UpdateModuleDirectCalls()
{
  if (!m_module || !m_library.IsOpen())
    return;
  const auto set_chunk_states = reinterpret_cast<StaticRecompSetChunkStatesFn>(
      m_library.GetSymbolAddress(STATICRECOMP_SET_CHUNK_STATES_SYMBOL));
  if (!set_chunk_states)
    return;
  const bool direct_calls = !m_lockstep_verifier->IsEnabled() &&
                            m_forced_fallback_ranges.empty() && !m_guest.host_call &&
                            (!m_rel_translation || m_rel_movable);
  m_direct_calls = direct_calls;
  UpdateFastEntries();
  set_chunk_states(direct_calls ? m_chunk_state.data() : nullptr,
                   direct_calls ? static_cast<u32>(m_chunk_state.size()) : 0u);
  NOTICE_LOG_FMT(POWERPC, "StaticRecomp: direct calls between chunks {}",
                 direct_calls ? "on" :
                                "off (lockstep, forced fallback, host calls or a moved REL)");
}

void StaticRecompCore::Shutdown()
{
  g_static_recomp_core = nullptr;
  m_sampler.reset();
  std::fprintf(stderr,
               "[staticrecomp] shutdown: native=%llu fallback=%llu native_exc=%llu hook_fb=%llu "
               "smc_failed=%u verifications=%llu reverify_events=%llu bursts=%llu cycles=%llu\n",
               (unsigned long long)m_native_dispatches, (unsigned long long)m_fallback_steps,
               (unsigned long long)m_native_exceptions,
               (unsigned long long)m_hook_fallback_instructions, m_failed_chunks,
               (unsigned long long)m_verifications, (unsigned long long)m_reverify_events,
               (unsigned long long)m_bursts, (unsigned long long)m_charged_cycles);
  if (m_fast_copies)
  {
    std::fprintf(stderr, "[staticrecomp] fast copies: %llu faults, %u functions checked instead\n",
                 (unsigned long long)m_fast_fault_count,
                 (unsigned)std::ranges::count(m_fast_faults, MAX_FAST_FAULTS));
  }
  std::vector<std::pair<u32, u64>> dispatch_samples(m_dispatch_samples.begin(),
                                                    m_dispatch_samples.end());
  std::sort(dispatch_samples.begin(), dispatch_samples.end(),
            [](const auto& left, const auto& right) { return left.second > right.second; });
  for (std::size_t i = 0; i < std::min<std::size_t>(dispatch_samples.size(), 16); ++i)
  {
    std::fprintf(stderr, "[staticrecomp] dispatch-site pc=%08x samples=%llu\n",
                 dispatch_samples[i].first,
                 static_cast<unsigned long long>(dispatch_samples[i].second));
  }
  if (m_fallback_stats && m_stats_ref_taken)
  {
    const double wall =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - m_stats_ref_time).count();
    const double emulated =
        static_cast<double>(m_system.GetCoreTiming().GetTicks() - m_stats_ref_ticks) /
        static_cast<double>(m_system.GetSystemTimers().GetTicksPerSecond());
    std::fprintf(stderr, "[staticrecomp] speed: %.1f s emulated in %.1f s = %.0f%%\n", emulated,
                 wall, wall > 0 ? 100.0 * emulated / wall : 0.0);
  }
  if (m_fallback_stats)
  {
    std::vector<std::pair<u32, u64>> by_opcode(m_fallback_by_opcode.begin(),
                                               m_fallback_by_opcode.end());
    std::sort(by_opcode.begin(), by_opcode.end(),
              [](const auto& left, const auto& right) { return left.second > right.second; });
    for (std::size_t i = 0; i < std::min<std::size_t>(by_opcode.size(), 24); ++i)
    {
      std::fprintf(stderr, "[staticrecomp] fallback opcode %u/%u: %llu\n", by_opcode[i].first >> 16,
                   by_opcode[i].first & 0xFFFFu, static_cast<unsigned long long>(by_opcode[i].second));
    }
    std::vector<std::pair<u32, std::pair<u32, u64>>> by_address(m_fallback_by_address.begin(),
                                                                m_fallback_by_address.end());
    std::sort(by_address.begin(), by_address.end(), [](const auto& left, const auto& right) {
      return left.second.second > right.second.second;
    });
    for (std::size_t i = 0; i < std::min<std::size_t>(by_address.size(), 40); ++i)
    {
      const auto& [address, site] = by_address[i];
      std::fprintf(stderr, "[staticrecomp] fallback at %08x (%08x %s): %llu\n", address, site.first,
                   Common::GekkoDisassembler::Disassemble(site.first, address).c_str(),
                   static_cast<unsigned long long>(site.second));
    }
    // Code the interpreter ran (no chunk there, or not verified), by 256-byte block.
    std::vector<std::pair<u32, u64>> interpreted(m_interpreted_by_block.begin(),
                                                 m_interpreted_by_block.end());
    std::sort(interpreted.begin(), interpreted.end(),
              [](const auto& left, const auto& right) { return left.second > right.second; });
    for (std::size_t i = 0; i < std::min<std::size_t>(interpreted.size(), 24); ++i)
    {
      std::fprintf(stderr, "[staticrecomp] interpreted %08x-%08x: %llu steps\n",
                   interpreted[i].first, interpreted[i].first + 0x100u,
                   static_cast<unsigned long long>(interpreted[i].second));
    }
    // STATICRECOMP_INTERPRETED_DUMP=<file>: the RAM of the busiest interpreted blocks, as
    // "address word" lines, to see what that code is.
    if (const char* dump = std::getenv("STATICRECOMP_INTERPRETED_DUMP"); dump && *dump)
    {
      if (std::FILE* file = std::fopen(dump, "w"))
      {
        auto& memory = m_system.GetMemory();
        for (std::size_t i = 0; i < std::min<std::size_t>(interpreted.size(), 8); ++i)
        {
          const u32 block = interpreted[i].first;
          if ((block >> 28) != 0x8 || (block & 0x01FFFFFFu) + 0x100u > memory.GetRamSizeReal())
            continue;
          const u8* bytes = memory.GetRAM() + (block & 0x01FFFFFFu);
          for (u32 offset = 0; offset < 0x100u; offset += 4)
          {
            const u32 word = (u32{bytes[offset]} << 24) | (u32{bytes[offset + 1]} << 16) |
                             (u32{bytes[offset + 2]} << 8) | bytes[offset + 3];
            std::fprintf(file, "%08x %08x %s\n", block + offset, word,
                         Common::GekkoDisassembler::Disassemble(word, block + offset).c_str());
          }
        }
        std::fclose(file);
      }
    }
  }
  NOTICE_LOG_FMT(POWERPC,
                 "StaticRecomp: shutdown. native_dispatches={} fallback_steps={} "
                 "native_exceptions={} hook_fallback_instructions={} smc_failed_chunks={} "
                 "verifications={} reverify_events={}",
                 m_native_dispatches, m_fallback_steps, m_native_exceptions,
                 m_hook_fallback_instructions, m_failed_chunks, m_verifications,
                 m_reverify_events);
  m_lockstep_verifier.reset();
  m_block_cache.Shutdown();
  m_module = nullptr;
  if (jo.fastmem_arena)
    m_system.GetMemory().ShutdownFastmemArena();
  jo.fastmem_arena = false;
  m_fast_copies = false;
  m_fast_code = nullptr;
  if (m_library.IsOpen())
  {
    // dlclose need not unload the module: don't leave it pointing at m_chunk_state.
    if (const auto set_chunk_states = reinterpret_cast<StaticRecompSetChunkStatesFn>(
            m_library.GetSymbolAddress(STATICRECOMP_SET_CHUNK_STATES_SYMBOL)))
    {
      set_chunk_states(nullptr, 0u);
    }
    m_library.Close();
  }

  if (m_fallback_jit)
  {
    m_fallback_jit->Shutdown();
    m_fallback_jit.reset();
  }
}

#ifdef ANDROID
// The user folder is on shared storage, which Android loads no code from: a module is copied into
// the app's internal files folder (where Sys is too) when it is new there or has changed, and
// loaded from that copy. Empty when that fails.
static std::string CopyModuleToInternalStorage(const std::string& source,
                                               const std::string& file_name)
{
  const std::string copy = File::GetSysDirectory() + "../StaticRecompModules/" + file_name;
  const std::string stamp_path = copy + ".stamp";
  struct stat info{};
  if (stat(source.c_str(), &info) != 0)
  {
    // The user removed the module.
    File::Delete(stamp_path, File::IfAbsentBehavior::NoConsoleWarning);
    File::Delete(copy, File::IfAbsentBehavior::NoConsoleWarning);
    return {};
  }
  const std::string stamp =
      fmt::format("{} {}", static_cast<u64>(info.st_size), static_cast<u64>(info.st_mtime));
  std::string current;
  if (File::Exists(copy) && File::ReadFileToString(stamp_path, current) && current == stamp)
    return copy;

  // Never write over a file that may be loaded: a new one takes its name.
  const std::string temporary = copy + ".tmp";
  File::CreateFullPath(copy);
  File::Delete(stamp_path, File::IfAbsentBehavior::NoConsoleWarning);
  if (!File::CopyRegularFile(source, temporary) || !File::Rename(temporary, copy))
  {
    ERROR_LOG_FMT(POWERPC, "StaticRecomp: could not copy '{}' to '{}'", source, copy);
    File::Delete(temporary, File::IfAbsentBehavior::NoConsoleWarning);
    return {};
  }
  File::WriteStringToFile(stamp_path, stamp);
  NOTICE_LOG_FMT(POWERPC, "StaticRecomp: copied '{}' to '{}'", source, copy);
  return copy;
}
#endif

// DolphinXR: where to look for a module when the host did not pass one explicitly. The
// STATICRECOMP_MODULE environment variable names a module file; otherwise
// <UserDir>/StaticRecompModules/g<GAMEID>_recomp.<dylib|so|dll>. On Apple embedded platforms
// (visionOS) apps may only load code signed inside their bundle, so the app's Frameworks folder
// comes first. Declared in StaticRecompModuleSource.h for front ends.
std::string FindStaticRecompModule(const std::string& game_id)
{
  if (const char* env = std::getenv("STATICRECOMP_MODULE"); env && *env)
    return env;
  if (game_id.empty())
    return {};
#if defined(_WIN32)
  constexpr const char* suffix = ".dll";
#elif defined(__APPLE__)
  constexpr const char* suffix = ".dylib";
#else
  constexpr const char* suffix = ".so";
#endif
  const std::string file_name = "g" + game_id + "_recomp" + suffix;
#if defined(__APPLE__) && defined(IPHONEOS)
  const std::string bundled = File::GetBundleDirectory() + "/Frameworks/" + file_name;
  if (File::Exists(bundled))
    return bundled;
#endif
  const std::string path = File::GetUserPath(D_USER_IDX) + "StaticRecompModules/" + file_name;
#ifdef ANDROID
  return CopyModuleToInternalStorage(path, file_name);
#else
  return File::Exists(path) ? path : std::string{};
#endif
}

void StaticRecompCore::LoadModule()
{
  const std::string game_id = SConfig::GetInstance().GetGameID();
  if (m_module_source.kind == StaticRecompModuleSource::Kind::None)
  {
    const std::string default_path = FindStaticRecompModule(game_id);
    if (default_path.empty())
    {
      NOTICE_LOG_FMT(POWERPC, "StaticRecomp: no module for '{}'; interpreter-only.", game_id);
      return;
    }
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: using module '{}'.", default_path);
    m_module_source = StaticRecompModuleSource::Dynamic(default_path);
  }

  if (const std::string problem = ProcessorProblem(); !problem.empty())
  {
    ERROR_LOG_FMT(POWERPC, "StaticRecomp: no module can run here: {}. Interpreter-only.", problem);
    return;
  }

  std::string path = m_module_source.path;
  const StaticRecompModuleDesc* desc = nullptr;
  if (m_module_source.kind == StaticRecompModuleSource::Kind::AttachedDescriptor)
  {
    desc = m_module_source.descriptor;
  }
  else
  {
    if (path.empty() || !File::Exists(path) || !m_library.Open(path.c_str()))
    {
      ERROR_LOG_FMT(POWERPC, "StaticRecomp: failed to open explicit module '{}'.", path);
      return;
    }
    const auto get_module = reinterpret_cast<StaticRecompGetModuleFn>(
        m_library.GetSymbolAddress(STATICRECOMP_GET_MODULE_SYMBOL));
    desc = get_module ? get_module() : nullptr;
  }

  const auto reject = [&](const std::string& why) {
    ERROR_LOG_FMT(POWERPC, "StaticRecomp: rejecting module '{}': {}. Interpreter-only.", path, why);
    m_module = nullptr;
    if (m_library.IsOpen())
      m_library.Close();
  };

  if (const std::string problem = DescriptorProblem(desc, game_id); !problem.empty())
    return reject(problem);

  m_module = desc;
  m_module_active = (desc != nullptr);
  m_has_rel_modules = desc->num_rel_modules != 0;
  m_chunk_state.assign(desc->num_chunk_ranges, CHUNK_UNVERIFIED);
  m_chunk_host_call_state.assign(desc->num_chunk_ranges, 0);
  m_effective_chunk_hashes.assign(desc->chunk_hashes,
                                  desc->chunk_hashes + desc->num_chunk_ranges);
  m_chunk_rel_sections.assign(desc->num_chunk_ranges, -1);
  for (u32 chunk_index = 0; chunk_index < desc->num_chunk_ranges; ++chunk_index)
  {
    const StaticRecompRange& chunk = desc->chunk_ranges[chunk_index];
    u32 flat_section = 0;
    for (u32 module_index = 0; module_index < desc->num_rel_modules; ++module_index)
    {
      const StaticRecompRelModule& module = desc->rel_modules[module_index];
      for (u32 section_index = 0; section_index < module.num_sections; ++section_index, ++flat_section)
      {
        const StaticRecompRelSection& section = module.sections[section_index];
        const u64 section_end = static_cast<u64>(section.linked_start) + section.size;
        if (chunk.start >= section.linked_start && chunk.end <= section_end)
          m_chunk_rel_sections[chunk_index] = static_cast<int>(flat_section);
      }
    }
  }
  m_active_rel_sections.clear();
  m_rel_module_ids.clear();
  for (u32 module_index = 0; module_index < desc->num_rel_modules; ++module_index)
    m_rel_module_ids.emplace_back(desc->rel_modules[module_index].module_id, module_index);
  std::sort(m_rel_module_ids.begin(), m_rel_module_ids.end());
  m_rel_mapping_generation = 0;
  m_failed_chunks = 0;
  m_lookup_ram_size = 0;
  m_lookup_exram_size = 0;
  m_chunk_lookup_table.clear();

  // DolphinXR: RELs compiled at canonical addresses (StaticRecompRelLayout). Their code reads the
  // bases, so a module that has the layout and cannot use it does not run at all.
  m_rel_layout = nullptr;
  m_rel_movable = false;
  m_lookup_canon_start = 0;
  m_lookup_canon_size = 0;
  if (const auto get_layout =
          m_library.IsOpen() ? reinterpret_cast<StaticRecompGetRelLayoutFn>(
                                   m_library.GetSymbolAddress(STATICRECOMP_GET_REL_LAYOUT_SYMBOL)) :
                               nullptr)
  {
    const StaticRecompRelLayout* layout = get_layout();
    if (!layout || layout->version != STATICRECOMP_REL_LAYOUT_VERSION || !layout->rel_slots ||
        !layout->bases || !layout->chunk_mask_first || !layout->mask_words || !m_has_rel_modules)
    {
      m_module = nullptr;
      m_module_active = false;
      return reject("malformed movable REL layout");
    }
    // The modules' canonical code: where the chunk lookup finds it. Never in MEM1 or MEM2, where
    // run-time addresses are looked up.
    u64 canon_start = ~0ull, canon_end = 0;
    for (u32 i = 0; i < desc->num_rel_modules; ++i)
    {
      for (u32 j = 0; j < desc->rel_modules[i].num_sections; ++j)
      {
        const StaticRecompRelSection& section = desc->rel_modules[i].sections[j];
        canon_start = std::min<u64>(canon_start, section.linked_start);
        canon_end = std::max<u64>(canon_end, u64{section.linked_start} + section.size);
      }
    }
    const auto overlaps = [&](u64 start, u64 size) {
      return canon_start < start + size && start < canon_end;
    };
    auto& memory = m_system.GetMemory();
    if (canon_end <= canon_start || overlaps(0x80000000ull, memory.GetRamSizeReal()) ||
        overlaps(0x90000000ull, memory.GetExRamSizeReal()))
    {
      m_module = nullptr;
      m_module_active = false;
      return reject(fmt::format("movable REL code at [{:08x},{:08x}) overlaps guest RAM",
                                canon_start, canon_end));
    }
    m_rel_layout = layout;
    m_rel_movable = true;
    std::fill(layout->bases, layout->bases + layout->num_slots, 0u);
    m_lookup_canon_start = static_cast<u32>(canon_start & ~3ull);
    m_lookup_canon_size = static_cast<u32>(canon_end - (canon_start & ~3ull));
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: {} REL(s) compiled at canonical addresses, {} slots",
                   desc->num_rel_modules, layout->num_slots);
  }

  if (m_module_source.host_call_range_contains)
  {
    for (u32 i = 0; i < desc->num_chunk_ranges; ++i)
      ChunkContainsHostCall(i);
  }

  std::fprintf(stderr, "[staticrecomp] module loaded: %s entry=0x%08X\n", path.c_str(),
               desc->entry_point);
  NOTICE_LOG_FMT(POWERPC,
                 "StaticRecomp: loaded module '{}' (game_id={} entry=0x{:08X} "
                 "code_ranges={} smc_ranges={})",
                 path, desc->game_id, desc->entry_point, desc->num_code_ranges,
                 desc->num_smc_ranges);
}

bool StaticRecompCore::IsBusyWaitLoop(u32 address)
{
  if (!m_busy_wait_skipping)
    return false;
  if (const auto it = m_busy_wait_loops.find(address); it != m_busy_wait_loops.end())
    return it->second;

  // Busy-wait loops are a few instructions; a short block reaches the branch back.
  constexpr std::size_t MAX_LOOP_INSTRUCTIONS = 32;
  if (m_busy_wait_code_buffer.size() < MAX_LOOP_INSTRUCTIONS)
    m_busy_wait_code_buffer.resize(MAX_LOOP_INSTRUCTIONS);
  // The analyzer fills these as it goes, as for a JIT block.
  PPCAnalyst::BlockStats stats{};
  PPCAnalyst::BlockRegStats gpa{};
  PPCAnalyst::BlockRegStats fpa{};
  PPCAnalyst::CodeBlock block;
  block.m_stats = &stats;
  block.m_gpa = &gpa;
  block.m_fpa = &fpa;
  analyzer.Analyze(address, &block, &m_busy_wait_code_buffer, MAX_LOOP_INSTRUCTIONS);
  bool busy_wait = false;
  for (u32 i = 0; i < block.m_num_instructions; ++i)
    busy_wait = busy_wait || m_busy_wait_code_buffer[i].branchIsIdleLoop;
  m_busy_wait_loops.emplace(address, busy_wait);
  if (busy_wait)
    NOTICE_LOG_FMT(POWERPC, "StaticRecomp: busy-wait loop at {:08x}: idle skipping", address);
  return busy_wait;
}

void StaticRecompCore::ClearCache()
{
  if (m_fallback_jit)
    m_fallback_jit->ClearCache();
  m_busy_wait_loops.clear();
  m_rel_list_seen = false;  // RAM may hold other modules now (a state load): read the list again.

  if (!m_module)
    return;
  std::fill(m_chunk_state.begin(), m_chunk_state.end(), u8{CHUNK_UNVERIFIED});
  UpdateFastEntries();
  m_failed_chunks = 0;
  ++m_reverify_events;
}
