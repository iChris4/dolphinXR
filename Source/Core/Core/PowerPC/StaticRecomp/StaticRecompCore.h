// RecompCore: StaticRecomp CPU core.
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/DynamicLibrary.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompABI.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompModuleSource.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompSampler.h"

namespace Core
{
class System;
}

namespace PowerPC
{
struct PowerPCState;
}

namespace StaticRecompLockstep
{
class StaticRecompLockstepVerifier;
}

// Executes statically recompiled per-game native code when the PC is covered by
// a loaded module; falls back to Dolphin's interpreter for everything else.
// With no module loaded this core is exactly an interpreter loop.
class StaticRecompCore : public JitBase
{
public:
  friend class StaticRecompLockstep::StaticRecompLockstepVerifier;

  explicit StaticRecompCore(Core::System& system, StaticRecompModuleSource module_source);
  StaticRecompCore(const StaticRecompCore&) = delete;
  StaticRecompCore(StaticRecompCore&&) = delete;
  StaticRecompCore& operator=(const StaticRecompCore&) = delete;
  StaticRecompCore& operator=(StaticRecompCore&&) = delete;
  ~StaticRecompCore() override;

  void Init() override;
  void Shutdown() override;

  void Run() override;
  void SingleStep() override;
  bool IsModuleActive() const;
  bool DispatchableAt(u32 address);
  bool FastDispatchableAt(u32 address);
  bool IsHostCallAddress(u32 address) const;
  bool ShouldYieldAt(u32 address);

  void ClearCache() override;
  void Jit(u32 em_address) override {}
  bool HandleFault(uintptr_t access_address, SContext* ctx) override;
  void ServeFault(u64* vectors);

  JitBaseBlockCache* GetBlockCache() override { return &m_block_cache; }
  void EraseSingleBlock(const JitBlock& block) override {}
  std::vector<MemoryStats> GetMemoryStats() const override { return {}; }
  std::size_t DisassembleNearCode(const JitBlock& block, std::ostream& stream) const override
  {
    return 0;
  }
  std::size_t DisassembleFarCode(const JitBlock& block, std::ostream& stream) const override
  {
    return 0;
  }
  const CommonAsmRoutinesBase* GetAsmRoutines() override { return nullptr; }
  const char* GetName() const override { return "StaticRecomp"; }

private:
  // JitBaseBlockCache with no generated blocks; exists so generic
  // icache-invalidation plumbing in JitInterface has a real object to talk
  // to, and to feed every invalidation into the SMC demotion guard (D4).
  class EmptyBlockCache : public JitBaseBlockCache
  {
  public:
    explicit EmptyBlockCache(StaticRecompCore& core) : JitBaseBlockCache(core), m_core(core) {}
    void WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest) override {}

  protected:
    void InvalidateICacheInternal(u32 physical_address, u32 address, u32 length,
                                  bool forced) override
    {
      m_core.OnICacheInvalidate(address, length);
    }

  private:
    StaticRecompCore& m_core;
  };

  void LoadModule();

  // DolphinXR: whether the guest code at `address` is a busy-wait loop (PPCAnalyst's test, the one
  // the JITs and the CachedInterpreter skip with CoreTiming::Idle), cached per address until
  // ClearCache. Asked only for a loop the module came back to the head of.
  bool IsBusyWaitLoop(u32 address);
  std::unordered_map<u32, bool> m_busy_wait_loops;
  PPCAnalyst::CodeBuffer m_busy_wait_code_buffer;
  // [Core] StaticRecompIdleSkip (a game's settings can turn it off), STATICRECOMP_NO_IDLE_SKIP=1.
  bool m_busy_wait_skipping = true;

  // D4 SMC guard, verify-on-entry model. Every chunk starts Unverified; the
  // first native dispatch into it hashes its guest RAM against the module's
  // recorded hash of the original text. An icache invalidation touching a
  // chunk resets it to Unverified (Dolphin invalidates while *loading* code,
  // so invalidation alone must not retire coverage); a hash mismatch (real
  // SMC) marks it Failed, interpreter-only until the next invalidation.
  enum ChunkState : u8
  {
    CHUNK_UNVERIFIED = 0,
    CHUNK_VERIFIED = 1,
    CHUNK_FAILED = 2,
  };

  void OnICacheInvalidate(u32 address, u32 length);
  int ChunkIndexOf(u32 address);
  bool IsForcedFallbackAddress(u32 address) const;
  bool ChunkContainsHostCall(u32 index) const;
  void VerifyChunk(u32 index);
  bool ResolveNativeAddress(u32 runtime_address, u32* linked_address, u32* rel_section_index);
  bool ResolveRuntimeAddress(u32 linked_address, u32* runtime_address) const;
  u32 TranslateRelAddress(u32 linked_address);
  void RefreshRelSections();

  static void SetPPCStateFromGuestState(const CPUState& s, PowerPC::PowerPCState& ppc);

  // D1 state residency: registers live in m_guest while native code runs;
  // full sync at every native-burst boundary.
  void SyncIn();   // Dolphin PowerPCState -> m_guest
  void SyncOut();  // m_guest -> Dolphin PowerPCState
  void AdvanceGuestTimebase(u64 cpu_cycles);

  // CPUState hooks (module -> chassis environment). `cpu->external_user_data`
  // is the StaticRecompCore*.
  static u64 HookExternalRead(CPUState* cpu, u32 ea, u8 size);
  static void HookExternalWrite(CPUState* cpu, u32 ea, u64 value, u8 size);
  static u32 HookExternalRead32(CPUState* cpu, u32 ea, u8 rid);
  static void HookExternalWrite32(CPUState* cpu, u32 ea, u32 value, u8 rid);
  static void* HookExternalPointer(CPUState* cpu, u32 ea, u32 size);
  static u32 HookSPRRead(CPUState* cpu, u16 spr, u32 cia);
  static void HookSPRWrite(CPUState* cpu, u16 spr, u32 value, u32 cia);
  static void HookCacheControl(CPUState* cpu, u8 operation, u32 ea, u32 cia);
  static void HookInstructionFallback(CPUState* cpu, u32 raw, u32 cia);
  static bool HookHostCall(CPUState* cpu, u32 address);

  // Keep Dolphin's MSR-derived state (translation mode, feature flags) in step
  // with the guest MSR before any MMU access or exception delivery.
  void PropagateGuestMSR();
  void UpdateModuleDirectCalls();
  bool m_direct_calls = false;

  // DolphinXR: a module with two copies of its functions (StaticRecompFastCode): its table follows
  // the chunk states.
  void InitFastCode();
  void SetFastCodeHost();
  static void HookFifoFlush(CPUState* cpu);
  static u32 HookAdvance(CPUState* cpu, u32 pc);
  static bool HookSystemCall(CPUState* cpu, u32 cia);
  void UpdateFastEntry(u32 index);
  void UpdateFastEntries();
  void CountFault(u32 index, u32 address);
  void SetChunkState(u32 index, u8 state)
  {
    m_chunk_state[index] = state;
    if (m_fast_code)
      UpdateFastEntry(index);
  }
  // With such a module m_guest.downcount is PowerPCState's, up to what the running code has yet to
  // write back: a hook works on the latter's, and the module on what the hook left.
  void SetGuestDowncount();
  class HookTiming
  {
  public:
    explicit HookTiming(StaticRecompCore& core);
    ~HookTiming();
    HookTiming(const HookTiming&) = delete;
    HookTiming& operator=(const HookTiming&) = delete;

  private:
    StaticRecompCore& m_core;
  };
  // A fault costs thousands of cycles: a function that touches hardware registers through a pointer
  // goes over to its checked copy after this many.
  static constexpr u8 MAX_FAST_FAULTS = 3;
  const StaticRecompFastCode* m_fast_code = nullptr;
  bool m_fast_copies = false;  // the fast copies may run (else every function runs checked)
  u32 m_fast_first = 0;
  u32 m_fast_last = ~0u;
  std::vector<u8> m_fast_faults;
  std::vector<std::pair<uintptr_t, u32>> m_fast_by_host;  // host address of a fast copy, chunk
  u64 m_fast_fault_count = 0;

  std::unique_ptr<StaticRecompLockstep::StaticRecompLockstepVerifier> m_lockstep_verifier;
  // STATICRECOMP_SAMPLER profiling (see StaticRecompSampler.h), set up on the first Run().
  std::unique_ptr<StaticRecomp::Sampler> m_sampler;
  bool m_sampler_checked = false;

  EmptyBlockCache m_block_cache{*this};

  CPUState m_guest{};
  Common::DynamicLibrary m_library;
  StaticRecompModuleSource m_module_source;
  const StaticRecompModuleDesc* m_module = nullptr;
  bool m_module_active = false;
  u32 m_host_call_passthrough_pc = 0;
  bool m_host_call_passthrough = false;
  std::unique_ptr<JitBase> m_fallback_jit;

  u64 m_native_dispatches = 0;
  u64 m_fallback_steps = 0;
  u64 m_native_exceptions = 0;
  u64 m_hook_fallback_instructions = 0;
  // STATICRECOMP_FALLBACK_STATS=1: the instructions the module hands to the interpreter, counted
  // by opcode (primary << 16 | extended) and by address (with the instruction word), printed at
  // shutdown. A diagnostic for making modules faster.
  bool m_fallback_stats = false;
  // With the stats: emulated time over wall time from 5 s after Init (past boot and a state
  // load), printed at shutdown as the average speed. CoreTiming ticks count idle-skipped time.
  std::chrono::steady_clock::time_point m_stats_init_time{};
  std::chrono::steady_clock::time_point m_stats_ref_time{};
  u64 m_stats_ref_ticks = 0;
  bool m_stats_ref_taken = false;
  std::unordered_map<u32, u64> m_fallback_by_opcode;
  std::unordered_map<u32, std::pair<u32, u64>> m_fallback_by_address;
  std::unordered_map<u32, u64> m_interpreted_by_block;  // interpreter steps by 256-byte block
  u64 m_timebase_cycle_remainder = 0;
  std::unordered_map<u32, u64> m_dispatch_samples;
  u64 m_bursts = 0;          // SyncIn..SyncOut native runs (diagnostic)
  u64 m_charged_cycles = 0;  // cycles flushed from module charges (diagnostic)

  // ctx->timebase is in TB ticks (1 tick per SystemTimers::TIMER_RATIO CPU
  // cycles), while module charges are CPU cycles. Deriving in-burst TB from a
  // SyncIn snapshot plus accumulated cycles keeps guest mftb monotonic and in
  // agreement with GetFakeTimeBase() at burst boundaries.
  u64 m_burst_tb_base = 0;    // GetFakeTimeBase() at the last SyncIn
  u64 m_burst_tb_cycles = 0;  // CPU cycles charged since that snapshot

  // D4 guard state: parallel to m_module->chunk_ranges.
  std::vector<u8> m_chunk_state;
  mutable std::vector<u8> m_chunk_host_call_state;
  std::vector<StaticRecompRange> m_forced_fallback_ranges;
  struct ActiveRelSection
  {
    u32 module_id;
    u32 section_index;
    u32 linked_start;
    u32 runtime_start;
    u32 size;
  };
  std::vector<ActiveRelSection> m_active_rel_sections;
  std::vector<int> m_chunk_rel_sections;
  std::vector<u64> m_effective_chunk_hashes;
  u64 m_rel_mapping_generation = 0;
  // DolphinXR: RefreshRelSections reads the OS module list, again only once its head or tail
  // changed, and scans RAM (games without the list) at most every couple of seconds.
  bool MatchRelHeader(const StaticRecompRelModule& module, u32 header_offset,
                      std::vector<ActiveRelSection>* sections) const;
  bool m_rel_list_seen = false;
  u32 m_rel_list_head = 0;
  u32 m_rel_list_tail = 0;
  // The descriptor's modules as (module id, index) pairs sorted by id: a header is only matched
  // against the modules with its id (Sonic Adventure DX has 268 modules).
  std::vector<std::pair<u32, u32>> m_rel_module_ids;
  template <typename F>
  void ForEachRelModuleWithId(u32 module_id, F&& f) const
  {
    auto it = std::lower_bound(m_rel_module_ids.begin(), m_rel_module_ids.end(),
                               std::pair<u32, u32>{module_id, 0u});
    for (; it != m_rel_module_ids.end() && it->first == module_id; ++it)
      f(it->second);
  }
  // A found REL section runs away from where it was recompiled: addresses need translating.
  // While none does (the REL recompiled at its load address, as build-module.sh --rel-base
  // does), REL chunks are looked up and hooked like main.dol's, at no cost per dispatch.
  bool m_rel_translation = false;
  // DolphinXR: a module whose RELs were compiled at canonical addresses (rel_link.py, F-Zero GX):
  // their code computes the addresses that depend on where the game linked them from the
  // layout's bases, which RefreshRelSections writes. Guest-visible code addresses stay run-time
  // ones, so neither memory accesses nor the pc need translating, and direct calls stay on.
  const StaticRecompRelLayout* m_rel_layout = nullptr;
  bool m_rel_movable = false;
  void UpdateRelBases(const std::vector<u32>& header_offsets);
  // A linked module with a section still at 0: OSLink enqueues a module before it writes its
  // sections' addresses (the bss last), so a refresh in between sees the bss at 0 (Sonic Adventure
  // 2 Battle's advertise module: its code then wrote its 400 KB of bss at address 0 and the title
  // screen came up as noise). The list is read again, and before a module chunk first runs, until
  // every base is known (a bounded number of times per change, in case one never is).
  bool m_rel_bases_incomplete = false;
  u32 m_rel_incomplete_rereads = 0;
  bool LineInActiveRelCode(u32 address) const
  {
    for (const ActiveRelSection& section : m_active_rel_sections)
    {
      if ((address & ~0x1Fu) - section.runtime_start < section.size + 0x20u)
        return true;
    }
    return false;
  }
  void ResetChunks(u32 linked_first, u32 linked_last);
  std::chrono::steady_clock::time_point m_rel_last_ram_scan{};
  u32 m_failed_chunks = 0;    // chunks currently failing verification (real SMC)
  u64 m_verifications = 0;    // chunk hash checks performed
  u64 m_reverify_events = 0;  // invalidations that reset a chunk to Unverified

  // Lookup table optimization for O(1) chunk searches
  std::vector<int> m_chunk_lookup_table;
  u32 m_lookup_ram_size = 0;
  u32 m_lookup_exram_size = 0;
  // Canonical REL code of a movable-REL module (past MEM1, or below 0x80000000 when big), after
  // RAM and EXRAM. It never overlaps either.
  u32 m_lookup_canon_start = 0;
  u32 m_lookup_canon_size = 0;
  int GetAddressLookupIndex(u32 address) const;
  void InitLookupTable(u32 ram_size, u32 exram_size);

  // Dispatch locality: most control transfers stay inside one chunk, so the
  // last hit short-circuits the chunk binary search on the hot path.
  mutable u32 m_last_chunk_index = 0;

  bool m_collect_dispatch_samples = false;
  bool m_has_rel_modules = false;
  u32 m_idle_pc = 0;

  // STATICRECOMP_REL_DUMP_PCS=<hex pc>[,...] with STATICRECOMP_REL_DUMP_DIR=<dir>: when the guest
  // reaches one of these pcs (a game's OSLink or OSLinkFixed, which take the module in r3), the
  // module is written to <dir>/rel_<id>.rel as it is before linking. For a game that assembles a
  // module in memory instead of reading it from the disc (F-Zero GX's fze.main): the module build
  // needs it, and only the running game can produce it. The pcs run in the interpreter.
  void MaybeDumpRel(u32 pc);
  std::vector<u32> m_rel_dump_pcs;
  std::string m_rel_dump_dir;
  std::unordered_set<u32> m_rel_dumped_ids;
};

extern StaticRecompCore* g_static_recomp_core;
u32 StaticRecompShouldYieldAt(u32 address);
