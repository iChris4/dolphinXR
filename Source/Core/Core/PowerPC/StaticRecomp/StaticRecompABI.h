// RecompCore: static-recomp per-game module ABI.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// This header is the contract between the chassis and a per-game native module
// (g<GAMEID>_recomp.<dylib|so|dll>). It is C, so module glue code written in C
// can include it directly.
//
// The guest CPU state layout is DolRecomp's CPUState, vendored verbatim under
// dolrecomp/ (provenance: GXRuntime include/core/cpu.h, CPU ABI v2 with the
// tail `downcount` cycle-charge accumulator; originally @ 9a40e03). Both sides
// may alternatively define CPUState by including GXRuntime's original header;
// the shared DOLRECOMP_CPU_H include guard makes that safe. Layout drift is
// guarded at load time via cpu_abi_version + cpu_state_size.

#ifndef STATICRECOMP_ABI_H
#define STATICRECOMP_ABI_H

#include "core/cpu.h"
#include "core/cpu_host.h"


#ifdef __cplusplus
extern "C" {
#endif

#ifndef MODERNGEKKO_MODULE_ABI_H

#define STATICRECOMP_ABI_VERSION 3u

typedef struct StaticRecompRange
{
  u32 start;  // guest effective address, inclusive
  u32 end;    // guest effective address, exclusive
} StaticRecompRange;

typedef struct StaticRecompRelSection
{
  u32 module_id;
  u32 section_index;
  u32 linked_start;
  u32 size;
} StaticRecompRelSection;

typedef struct StaticRecompRelModule
{
  u32 module_id;
  u32 version;
  u32 section_count;
  u32 section_info_offset;
  u32 file_size;
  const StaticRecompRelSection* sections;
  u32 num_sections;
} StaticRecompRelModule;

typedef struct StaticRecompModuleDesc
{
  u32 abi_version;      // must equal STATICRECOMP_ABI_VERSION
  u32 cpu_abi_version;  // must equal GXRUNTIME_CPU_ABI_VERSION
  u32 cpu_state_size;   // must equal sizeof(CPUState) on the chassis side
  char game_id[8];      // e.g. "G4QE01", NUL-terminated
  u32 entry_point;      // guest entry PC the module was generated for (informational)

  // Execute one recompiled segment starting at `address`. Returns 1 if the
  // address was covered and executed (ctx->pc now holds the next PC), 0 if the
  // address is not covered by this module.
  int (*dispatch)(CPUState* ctx, u32 address);

  // Called by the chassis after it loads fresh register state into ctx
  // (e.g. re-arms host FP rounding from ctx->fpscr). May be NULL.
  void (*on_state_loaded)(CPUState* ctx);

  // Guest address ranges covered by dispatch(). Sorted, non-overlapping.
  const StaticRecompRange* code_ranges;
  u32 num_code_ranges;

  // Known self-modifying-code sites (candidate patch instructions) enumerated
  // by the recompiler. Enforcement policy lives in the chassis.
  const StaticRecompRange* smc_ranges;
  u32 num_smc_ranges;

  // Recompiled translation units ("chunks"), sorted, non-overlapping, and
  // exactly tiling code_ranges, plus the FNV-1a 64 hash of each chunk's
  // original text bytes (ABI v2). The chassis verifies a chunk's guest RAM
  // against its hash before the first native dispatch into it and again
  // after any icache invalidation that touches it; a mismatch (real SMC)
  // retires the chunk to the interpreter until the next invalidation.
  const StaticRecompRange* chunk_ranges;
  u32 num_chunk_ranges;
  const u64* chunk_hashes;
  const StaticRecompRelModule* rel_modules;
  u32 num_rel_modules;
} StaticRecompModuleDesc;

// The single symbol a module must export:
//   const StaticRecompModuleDesc* staticrecomp_get_module(void);
typedef const StaticRecompModuleDesc* (*StaticRecompGetModuleFn)(void);
#define STATICRECOMP_GET_MODULE_SYMBOL "staticrecomp_get_module"

// DolphinXR, optional export: the chassis hands the module its per-chunk states (parallel to
// chunk_ranges), or NULL. A module built with DolRecomp --direct-calls calls another chunk
// directly only while its state is STATICRECOMP_CHUNK_VERIFIED (guest RAM holds the code it was
// compiled from); otherwise it returns, and the chassis verifies and dispatches as usual.
typedef void (*StaticRecompSetChunkStatesFn)(const u8* states, u32 count);
#define STATICRECOMP_SET_CHUNK_STATES_SYMBOL "staticrecomp_set_chunk_states"
#define STATICRECOMP_CHUNK_VERIFIED 1u

// DolphinXR, optional export: modules (RELs) compiled at canonical addresses that run wherever the
// game links them (Tools/StaticRecomp/rel_link.py; F-Zero GX). The descriptor's rel_modules name
// them, with their code sections at the canonical addresses. Their code computes every address
// that depends on where the game linked them from `bases`: the run-time start of each module
// section (slot), which the chassis writes from the module's header once the game has linked it,
// and 0 while it is not linked. Code addresses in ctx->pc stay run-time ones; dispatch() takes the
// canonical address of the chunk. A chunk's hash leaves out (as zero) the words OSLink rewrites,
// listed per chunk: chunk i's are mask_words[chunk_mask_first[i] .. chunk_mask_first[i + 1]),
// as canonical addresses.
typedef struct StaticRecompRelSlot
{
  u32 module_id;  // 0: no section
  u32 section_index;
  u32 canonical_start;
  u32 size;
} StaticRecompRelSlot;

typedef struct StaticRecompRelLayout
{
  u32 version;  // STATICRECOMP_REL_LAYOUT_VERSION
  const StaticRecompRelSlot* rel_slots;  // not "slots": a macro in Qt
  u32 num_slots;
  u32* bases;  // num_slots entries, written by the chassis
  const u32* chunk_mask_first;  // num_chunk_ranges + 1 entries
  const u32* mask_words;
} StaticRecompRelLayout;

#define STATICRECOMP_REL_LAYOUT_VERSION 1u
typedef const StaticRecompRelLayout* (*StaticRecompGetRelLayoutFn)(void);
#define STATICRECOMP_GET_REL_LAYOUT_SYMBOL "staticrecomp_get_rel_layout"

// DolphinXR, optional export: a module with two copies of its functions (Tools/StaticRecomp/
// locals.py). The calls of both go through `table`, which the chassis fills, by chunk: `absent`
// (returns at once, and the chassis dispatches) unless the chunk is verified; `checked`, the copy
// that checks its memory accesses; or `fast` (NULL where there is none), which reads and writes
// *memory + address directly. `*memory` is a view of the guest's address space as the MMU maps it,
// with 2 GB of guard on each side: the chassis handles the accesses that fault, and puts `checked`
// in the place of a function that keeps faulting. For such a module, CPUState::downcount is the
// cycles left in the time slice: loops run until none is. The chassis fills `*host` (GXRuntime's
// core/cpu_host.h) before anything runs.
typedef struct StaticRecompFastCode
{
  u32 version;  // STATICRECOMP_FAST_CODE_VERSION
  u32 num_chunks;
  const void** table;
  const void* const* fast;
  const void* const* checked;
  const void* const* absent;
  u8** memory;
  GXVHost* host;
} StaticRecompFastCode;

#define STATICRECOMP_FAST_CODE_VERSION 1u
typedef const StaticRecompFastCode* (*StaticRecompGetFastCodeFn)(void);
#define STATICRECOMP_GET_FAST_CODE_SYMBOL "staticrecomp_get_fast_code"

#endif  // MODERNGEKKO_MODULE_ABI_H

#ifdef __cplusplus
}
#endif

#endif  // STATICRECOMP_ABI_H
