// DolphinXR: the fast copies of a module's functions (StaticRecompFastCode, written by
// Tools/StaticRecomp/locals.py).
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>

#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/MachineContext.h"
#include "Core/MemTools.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompAccessArm64.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompCore.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompLockstep.h"
#include "Core/System.h"

#if defined(_M_X86_64) && !defined(_M_GENERIC)
#define FAST_CODE_X86_64
#elif defined(_M_ARM_64) && defined(__linux__) && !defined(_M_GENERIC)
#define FAST_CODE_ARM_64
#endif

#if defined(FAST_CODE_ARM_64)
// On arm64 the faults come as signals, in whose handler Dolphin's hardware code must not run: it
// takes locks, starts threads, and may fault itself. So the handler only decodes the access and
// sends the thread to StaticRecompFaultEntry, which makes the access and faults again at
// StaticRecompFaultExit. There the handler puts every register back, and the game's code goes on.
// The vector registers are kept here, as they are not where every system lets a handler write them.
extern "C" {
void StaticRecompFaultEntry();
extern const u8 StaticRecompFaultExit[];
__attribute__((visibility("hidden"), used)) void StaticRecompServeFault(void* core, u64* vectors);
}
__asm__(R"(
  .text
  .p2align 4
  .globl StaticRecompFaultEntry
  .hidden StaticRecompFaultEntry
  .type StaticRecompFaultEntry, %function
StaticRecompFaultEntry:
  sub sp, sp, #512
  stp q0, q1, [sp]
  stp q2, q3, [sp, #32]
  stp q4, q5, [sp, #64]
  stp q6, q7, [sp, #96]
  stp q8, q9, [sp, #128]
  stp q10, q11, [sp, #160]
  stp q12, q13, [sp, #192]
  stp q14, q15, [sp, #224]
  stp q16, q17, [sp, #256]
  stp q18, q19, [sp, #288]
  stp q20, q21, [sp, #320]
  stp q22, q23, [sp, #352]
  stp q24, q25, [sp, #384]
  stp q26, q27, [sp, #416]
  stp q28, q29, [sp, #448]
  stp q30, q31, [sp, #480]
  mov x1, sp
  bl StaticRecompServeFault
  ldp q0, q1, [sp]
  ldp q2, q3, [sp, #32]
  ldp q4, q5, [sp, #64]
  ldp q6, q7, [sp, #96]
  ldp q8, q9, [sp, #128]
  ldp q10, q11, [sp, #160]
  ldp q12, q13, [sp, #192]
  ldp q14, q15, [sp, #224]
  ldp q16, q17, [sp, #256]
  ldp q18, q19, [sp, #288]
  ldp q20, q21, [sp, #320]
  ldp q22, q23, [sp, #352]
  ldp q24, q25, [sp, #384]
  ldp q26, q27, [sp, #416]
  ldp q28, q29, [sp, #448]
  ldp q30, q31, [sp, #480]
  mov x0, xzr
  .globl StaticRecompFaultExit
  .hidden StaticRecompFaultExit
StaticRecompFaultExit:
  str wzr, [x0]
  brk #0
  .size StaticRecompFaultEntry, . - StaticRecompFaultEntry
)");
#endif

namespace
{
#if defined(FAST_CODE_X86_64)
constexpr bool CAN_HANDLE_FAULTS = true;

struct Access
{
  u8 size = 0;
  bool write = false;
  bool swapped = false;  // MOVBE: the register holds the value in the host's order
  bool high_byte = false;
  u8 reg = 0;
  u8 length = 0;
};

// The instructions of cpu_direct.h: MOVBE both ways, MOVZX from 8 and 16 bits, and MOV of a byte.
std::optional<Access> DecodeAccess(const u8* const code)
{
  const u8* p = code;
  Access access;
  const bool operand16 = *p == 0x66;
  if (operand16)
    ++p;
  const u8 rex = (*p & 0xF0) == 0x40 ? *p++ : 0;
  if (p[0] == 0x0F && p[1] == 0x38 && (p[2] == 0xF0 || p[2] == 0xF1))
  {
    access.size = (rex & 8) != 0 ? 8 : operand16 ? 2 : 4;
    access.write = p[2] == 0xF1;
    access.swapped = true;
    p += 3;
  }
  else if (p[0] == 0x0F && (p[1] == 0xB6 || p[1] == 0xB7))
  {
    access.size = p[1] == 0xB6 ? 1 : 2;
    p += 2;
  }
  else if (p[0] == 0x88)
  {
    access.size = 1;
    access.write = true;
    p += 1;
  }
  else
  {
    return std::nullopt;
  }

  const u8 modrm = *p++;
  const u8 mod = modrm >> 6;
  const u8 rm = modrm & 7;
  if (mod == 3)
    return std::nullopt;
  access.reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
  access.high_byte = access.size == 1 && access.write && rex == 0 && access.reg >= 4;
  bool displacement32 = mod == 2 || (mod == 0 && rm == 5);
  if (rm == 4)
  {
    const u8 sib = *p++;
    displacement32 = displacement32 || (mod == 0 && (sib & 7) == 5);
  }
  p += displacement32 ? 4 : mod == 1 ? 1 : 0;
  access.length = static_cast<u8>(p - code);
  return access;
}

u64* Register(SContext* ctx, u8 reg)
{
  switch (reg)
  {
  case 0:
    return reinterpret_cast<u64*>(&ctx->CTX_RAX);
  case 1:
    return reinterpret_cast<u64*>(&ctx->CTX_RCX);
  case 2:
    return reinterpret_cast<u64*>(&ctx->CTX_RDX);
  case 3:
    return reinterpret_cast<u64*>(&ctx->CTX_RBX);
  case 4:
    return reinterpret_cast<u64*>(&ctx->CTX_RSP);
  case 5:
    return reinterpret_cast<u64*>(&ctx->CTX_RBP);
  case 6:
    return reinterpret_cast<u64*>(&ctx->CTX_RSI);
  case 7:
    return reinterpret_cast<u64*>(&ctx->CTX_RDI);
  case 8:
    return reinterpret_cast<u64*>(&ctx->CTX_R8);
  case 9:
    return reinterpret_cast<u64*>(&ctx->CTX_R9);
  case 10:
    return reinterpret_cast<u64*>(&ctx->CTX_R10);
  case 11:
    return reinterpret_cast<u64*>(&ctx->CTX_R11);
  case 12:
    return reinterpret_cast<u64*>(&ctx->CTX_R12);
  case 13:
    return reinterpret_cast<u64*>(&ctx->CTX_R13);
  case 14:
    return reinterpret_cast<u64*>(&ctx->CTX_R14);
  default:
    return reinterpret_cast<u64*>(&ctx->CTX_R15);
  }
}
#elif defined(FAST_CODE_ARM_64)
constexpr bool CAN_HANDLE_FAULTS = true;

// The access being made for a fast copy, and the registers to put back after it. (There is one CPU
// thread, and no guest code runs during the access.)
struct FaultInFlight
{
  u32 function = 0;
  u32 address = 0;
  Arm64Access access{};
  std::array<u64, 31> regs{};
  u64 sp = 0;
  u64 pc = 0;
  u64 pstate = 0;
};
FaultInFlight s_fault;
#else
constexpr bool CAN_HANDLE_FAULTS = false;
#endif
}  // namespace

#if defined(FAST_CODE_ARM_64)
void StaticRecompServeFault(void* core, u64* vectors)
{
  static_cast<StaticRecompCore*>(core)->ServeFault(vectors);
}
#endif

void StaticRecompCore::InitFastCode()
{
  m_fast_code = nullptr;
  m_fast_copies = false;
  if (!m_module || !m_library.IsOpen())
    return;
  const auto get_fast_code = reinterpret_cast<StaticRecompGetFastCodeFn>(
      m_library.GetSymbolAddress(STATICRECOMP_GET_FAST_CODE_SYMBOL));
  const StaticRecompFastCode* const code = get_fast_code ? get_fast_code() : nullptr;
  if (!code || code->version != STATICRECOMP_FAST_CODE_VERSION ||
      code->num_chunks != m_module->num_chunk_ranges)
  {
    return;
  }
  m_fast_code = code;
  m_fast_faults.assign(code->num_chunks, 0);
  auto& ppc = m_system.GetPPCState();

  // The fast copies do what the JITs do with their default settings; these ask for more.
  // STATICRECOMP_FAST=0 leaves them out, and =<first>-<last> all but these chunks (to find a
  // function whose fast copy is wrong).
  const char* const wanted = std::getenv("STATICRECOMP_FAST");
  m_fast_first = 0;
  m_fast_last = ~0u;
  const bool range = wanted && std::sscanf(wanted, "%u-%u", &m_fast_first, &m_fast_last) == 2;
  std::string why;
  if (wanted && *wanted == '0' && !range)
    why = "STATICRECOMP_FAST=0";
  else if (!CAN_HANDLE_FAULTS || !EMM::IsExceptionHandlerSupported() ||
           !Config::Get(Config::MAIN_FASTMEM))
    why = "no fastmem";
  else if (m_lockstep_verifier->IsEnabled())
  {
    why = "lockstep";
    std::fprintf(stderr, "[lockstep] this module's code is of the fast style, which leaves out the "
                         "registers nothing reads: build it with -CodeStyle exact.\n");
  }
  else if (m_system.IsMMUMode() || m_system.IsPauseOnPanicMode() || ppc.m_enable_dcache ||
           Config::Get(Config::MAIN_FPRF))
    why = "the game's settings need the checked ones";
  else if (InitFastmemArena(); !jo.fastmem_arena)
    why = "no memory view";
  m_fast_copies = why.empty();
  if (m_fast_copies)
  {
    *code->memory = m_system.GetMemory().GetLogicalBase();
    m_fast_by_host.clear();
    for (u32 i = 0; i < code->num_chunks; ++i)
    {
      if (code->fast[i])
        m_fast_by_host.emplace_back(reinterpret_cast<uintptr_t>(code->fast[i]), i);
    }
    std::sort(m_fast_by_host.begin(), m_fast_by_host.end());
  }
  NOTICE_LOG_FMT(POWERPC, "StaticRecomp: fast copies of the functions {}",
                 m_fast_copies ? "on" : "off: " + why);
}

// What the module's code asks of Dolphin. Set when the CPU thread starts: all of it is in place
// then.
void StaticRecompCore::SetFastCodeHost()
{
  if (!m_fast_code)
    return;
  auto& ppc = m_system.GetPPCState();
  GXVHost& host = *m_fast_code->host;
  host.fifo = &ppc.gather_pipe_ptr;
  host.fifo_full = ppc.gather_pipe_base_ptr + GPFifo::GATHER_PIPE_SIZE;
  host.fifo_flush = HookFifoFlush;
  host.exceptions = &ppc.Exceptions;
  host.advance = HookAdvance;
  host.system_call = HookSystemCall;
  // Most data cache instructions flush what the GPU or the DSP reads: they only matter to code, or
  // with an emulated data cache.
  host.code_first = 0;
  host.code_span = ~0u;
  if (!ppc.m_enable_dcache && !m_fallback_jit && !m_rel_translation && !m_rel_movable)
  {
    host.code_first = m_module->chunk_ranges[0].start & ~31u;
    host.code_span = m_module->chunk_ranges[m_fast_code->num_chunks - 1].end - host.code_first;
  }
}

void StaticRecompCore::SetGuestDowncount()
{
  m_guest.downcount = m_system.GetPPCState().downcount;
  m_guest.timebase = m_system.GetSystemTimers().GetFakeTimeBase();
  m_fast_code->host->slice = m_guest.downcount;
}

StaticRecompCore::HookTiming::HookTiming(StaticRecompCore& core) : m_core(core)
{
  if (m_core.m_fast_code)
    m_core.m_system.GetPPCState().downcount = static_cast<int>(m_core.m_guest.downcount);
}

StaticRecompCore::HookTiming::~HookTiming()
{
  // Nothing moved unless Dolphin cut the time slice (an event it scheduled, an exception).
  if (m_core.m_fast_code && m_core.m_guest.downcount != m_core.m_system.GetPPCState().downcount)
  {
    m_core.SetGuestDowncount();
  }
}

void StaticRecompCore::HookFifoFlush(CPUState* cpu)
{
  auto* core = static_cast<StaticRecompCore*>(cpu->external_user_data);
  const HookTiming timing(*core);
  core->m_system.GetGPFifo().FastCheckGatherPipe();
}

// The time slice is over in a loop of a fast copy, `pc`. Leaving would send every function under it
// back to the run loop, and what is left of each to its checked copy: do what the run loop does
// between two slices here, and go on, unless something changed the guest's state (an interrupt) or
// wants the CPU thread.
u32 StaticRecompCore::HookAdvance(CPUState* cpu, u32 pc)
{
  auto* core = static_cast<StaticRecompCore*>(cpu->external_user_data);
  auto& system = core->m_system;
  auto& ppc = system.GetPPCState();
  const CPU::State* const state = system.GetCPU().GetStatePtr();
  if (*state != CPU::State::Running)
    return pc;
  cpu->pc = pc;
  core->SyncOut();
  const u64 reverify_events = core->m_reverify_events;
  const u32 stack = cpu->gpr[1];
  system.GetCoreTiming().Advance();
  if (core->m_has_rel_modules)
    core->RefreshRelSections();
  if (ppc.pc == pc && ppc.msr.Hex == cpu->msr && ppc.gpr[1] == stack && ppc.downcount > 0 &&
      core->m_reverify_events == reverify_events && *state == CPU::State::Running)
  {
    core->SetGuestDowncount();
    return 0;
  }
  core->SyncIn();
  return ppc.pc;
}

// The Wii OS runs `sc` after each cache flush, for a handler that only touches HID0 (it makes the
// bus broadcast a sync). Do what it does when it is that handler.
bool StaticRecompCore::HookSystemCall(CPUState* cpu, u32 cia)
{
  static constexpr std::array<u32, 7> SYNC_HANDLER = {
      0x7D30FAA6,  // mfspr r9, HID0
      0x612A0008,  // ori r10, r9, 8
      0x7D50FBA6,  // mtspr HID0, r10
      0x4C00012C,  // isync
      0x7C0004AC,  // sync
      0x7D30FBA6,  // mtspr HID0, r9
      0x4C000064,  // rfi
  };
  constexpr u32 VECTOR = 0xC00;
  constexpr s64 CYCLES = 10;
  auto* core = static_cast<StaticRecompCore*>(cpu->external_user_data);
  const UReg_MSR msr{cpu->msr};
  if (msr.IP || !cpu->ram)
    return false;
  for (size_t i = 0; i < SYNC_HANDLER.size(); ++i)
  {
    if (Common::swap32(cpu->ram + VECTOR + i * sizeof(u32)) != SYNC_HANDLER[i])
      return false;
  }
  cpu->gpr[9] = core->m_system.GetPPCState().spr[SPR_HID0];
  cpu->gpr[10] = cpu->gpr[9] | 8;
  cpu->srr0 = cia + 4;
  cpu->srr1 = cpu->msr & 0x87C0FFFF;
  cpu->downcount -= CYCLES;
  return true;
}

void StaticRecompCore::UpdateFastEntry(u32 index)
{
  const StaticRecompFastCode& code = *m_fast_code;
  if (!m_direct_calls || m_chunk_state[index] != CHUNK_VERIFIED)
    code.table[index] = code.absent[index];
  else if (m_fast_copies && code.fast[index] && m_fast_faults[index] < MAX_FAST_FAULTS &&
           index >= m_fast_first && index <= m_fast_last)
    code.table[index] = code.fast[index];
  else
    code.table[index] = code.checked[index];
}

void StaticRecompCore::UpdateFastEntries()
{
  if (!m_fast_code)
    return;
  for (u32 i = 0; i < m_fast_code->num_chunks; ++i)
    UpdateFastEntry(i);
}

// An access of a fast copy to something that is not plain memory: made through the MMU, then the
// function goes on after it.
bool StaticRecompCore::HandleFault(uintptr_t access_address, SContext* ctx)
{
#if defined(FAST_CODE_X86_64) || defined(FAST_CODE_ARM_64)
  if (!m_fast_copies || !Core::IsCPUThread())
    return false;
#if defined(FAST_CODE_X86_64)
  const uintptr_t pc = static_cast<uintptr_t>(ctx->CTX_RIP);
#else
  const uintptr_t pc = static_cast<uintptr_t>(ctx->CTX_PC);
  if (pc == reinterpret_cast<uintptr_t>(StaticRecompFaultExit))
  {
    for (size_t i = 0; i < s_fault.regs.size(); ++i)
      ctx->CTX_REG(i) = s_fault.regs[i];
    ctx->CTX_SP = s_fault.sp;
    ctx->CTX_PC = s_fault.pc;
    ctx->pstate = s_fault.pstate;
    return true;
  }
#endif
  constexpr uintptr_t GUARD = 0x80000000u;
  const uintptr_t base = reinterpret_cast<uintptr_t>(*m_fast_code->memory);
  if (access_address < base - GUARD || access_address >= base + 0x100000000ull + GUARD)
    return false;
  const auto after = std::upper_bound(m_fast_by_host.begin(), m_fast_by_host.end(),
                                      std::pair<uintptr_t, u32>{pc, ~0u});
  constexpr uintptr_t MAX_FUNCTION_SIZE = 0x100000;
  if (after == m_fast_by_host.begin() || pc - std::prev(after)->first > MAX_FUNCTION_SIZE)
    return false;
  const u32 index = std::prev(after)->second;

#if defined(FAST_CODE_X86_64)
  const std::optional<Access> access = DecodeAccess(reinterpret_cast<const u8*>(pc));
  if (!access)
    return false;
  const u32 address = static_cast<u32>(access_address - base);
  CountFault(index, address);
  u64* const reg = Register(ctx, access->reg);
  if (access->write)
  {
    const u64 value = access->high_byte ? *Register(ctx, access->reg - 4) >> 8 : *reg;
    const u64 mask = access->size == 8 ? ~u64{0} : (u64{1} << (access->size * 8)) - 1;
    HookExternalWrite(&m_guest, address, value & mask, access->size);
  }
  else
  {
    const u64 value = HookExternalRead(&m_guest, address, access->size);
    if (access->size == 2 && !access->swapped)
      *reg = Common::swap16(static_cast<u16>(value));  // read as the bytes are, swapped after
    else
      *reg = value;
  }
  ctx->CTX_RIP += access->length;
#else
  for (size_t i = 0; i < s_fault.regs.size(); ++i)
    s_fault.regs[i] = ctx->CTX_REG(i);
  s_fault.sp = ctx->CTX_SP;
  s_fault.pc = pc + sizeof(u32);
  s_fault.pstate = ctx->pstate;
  if (!DecodeArm64Access(*reinterpret_cast<const u32*>(pc), s_fault.regs.data(), s_fault.sp,
                         &s_fault.access))
  {
    return false;
  }
  s_fault.function = index;
  s_fault.address = static_cast<u32>(s_fault.access.address - base);
  ctx->CTX_REG(0) = reinterpret_cast<uintptr_t>(this);
  ctx->CTX_SP = s_fault.sp & ~u64{15};
  ctx->CTX_PC = reinterpret_cast<uintptr_t>(&StaticRecompFaultEntry);
#endif
  return true;
#else
  return false;
#endif
}

void StaticRecompCore::CountFault(u32 index, u32 address)
{
  ++m_fast_fault_count;
  if (m_fast_faults[index] < MAX_FAST_FAULTS && ++m_fast_faults[index] == MAX_FAST_FAULTS)
  {
    UpdateFastEntry(index);
    INFO_LOG_FMT(POWERPC,
                 "StaticRecomp: the checked copy of {:08X} from now on, it accesses {:08X}",
                 m_module->chunk_ranges[index].start, address);
  }
}

// The second half of HandleFault on arm64, out of the signal handler. `vectors`: q0 to q31.
void StaticRecompCore::ServeFault(u64* vectors)
{
#if defined(FAST_CODE_ARM_64)
  CountFault(s_fault.function, s_fault.address);
  const Arm64Access& access = s_fault.access;
  // The code swaps the bytes itself.
  const auto swap = [&access](u64 value) {
    return Common::swap64(value) >> (64 - 8 * access.size);
  };
  u64 loaded = 0;
  if (access.write)
  {
    const u64 value = Arm64StoredValue(&access, s_fault.regs.data(), vectors);
    HookExternalWrite(&m_guest, s_fault.address, swap(value), access.size);
  }
  else
  {
    loaded = swap(HookExternalRead(&m_guest, s_fault.address, access.size));
  }
  FinishArm64Access(&access, loaded, s_fault.regs.data(), &s_fault.sp, vectors);
#endif
}
