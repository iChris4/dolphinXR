// Compares the two copies of a recompiled module's functions (locals.py): the fast one must do what
// the checked one does. Run by compare_copies.py.
//
//   compare_copies <module.dll or .so> <sites file> <runs> <first> <last> [deep]
//
// Each run starts both copies of a function on the same random registers and memory, and compares
// what they leave: memory, the gather pipe, the hardware accesses, the calls with their arguments,
// the registers, the cycles. The memory is an empty 4 GB address space whose pages get their
// (random, but always the same) contents when a copy first touches them. The functions they call
// are replaced by a stub that changes every register a call may change; with `deep` they are the
// real ones, in the same copy: that also tests which registers a function has to hand over.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "StaticRecompABI.h"
#include "core/cpu.h"
#include "core/cpu_host.h"
#if defined(__aarch64__)
#include "StaticRecompAccessArm64.h"
#endif

#define MAX_PAGES 600
#define MAX_EVENTS 4000
#define MAX_FIFO 65536
#define PAGE 4096u
#define GUARD 0x80000000ull
#define RETURN_ADDRESS 0x80001230u
#define STACK 0x81700000u
#define SLICE 60000

#if defined(__x86_64__)
#define CONVENTION __attribute__((sysv_abi))
#else
#define CONVENTION
#endif
typedef CONVENTION u32 (*Function)(CPUState*, u32);

// The registers that are compared at a point: only what the fast copy writes back there.
typedef struct
{
  u32 gpr, fpr, ps1;
} Mask;

typedef enum
{
  EVENT_CALL,
  EVENT_READ,
  EVENT_WRITE,
  EVENT_INTERPRET,
  EVENT_SPR_READ,
  EVENT_SPR_WRITE,
} EventKind;

typedef struct
{
  EventKind kind;
  u32 address;
  u32 gpr[8];  // r3 to r10 of a call
  u64 fpr[8];  // f1 to f8
  u64 ps1[8];
} Event;

typedef struct
{
  u32 number;
  u8* host;
  u32 data[PAGE / 4];
} PageCopy;

// Why a run says nothing about the function.
enum
{
  TOO_MANY_EVENTS = 1,
  INTERPRETED = 2,
  SYSTEM_CALL = 4,
  STACK_OVERFLOW = 8,
  OUTSIDE_MEMORY = 16,
  TOO_MANY_PAGES = 32,
  TIME_SLICE_OVER = 64,
  EXCEPTION = 128,
  RANDOM_HARDWARE_ADDRESS = 256,
  CRASH = 512,
  UNKNOWN_INSTRUCTION = 1024,
};

typedef struct
{
  CPUState cpu;
  u32 pc;
  Event* events;
  u32 num_events;
  PageCopy* pages;
  u32 num_pages;
  u8* fifo;
  u32 fifo_size;
  u32 invalid;
} Run;

static Run s_runs[2];  // checked, fast
static Run* s_run;
static u32 s_invalid;
static u64 s_seed;
static u32 s_calls;
static bool s_deep;
static u8* s_memory;

static const StaticRecompModuleDesc* s_module;
static const StaticRecompFastCode* s_code;
static u32 s_count;
static bool* s_helper;  // saves or restores registers for its caller: never replaced by the stub
static Mask* s_return_masks;
static Mask* s_tail_masks;
static u32 s_num_sites;
static u32* s_sites;
static Mask* s_site_masks;

static u8 s_pipe[256];
static u8* s_pipe_at = s_pipe;
static const u32 s_no_exceptions;

// --- Random contents ---

static u64 Mix(u64 x)
{
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

static float RandomFloat(u64 r)
{
  static const float COMMON[] = {0.f,  1.f,   -1.f,  0.5f,       2.f,     100.f,
                                 -0.f, 1e-6f, 255.f, 3.1415927f, 32768.f, 1e10f};
  if ((r & 3) == 0)
    return COMMON[(r >> 8) % 12];
  return (float)((double)(s32)(r >> 32) / 2147483648.0 * (double)(1u << ((r >> 2) & 15)) / 16.0);
}

// What a word of a game may be: a small number, a pointer to data or to a function, a float.
static u32 RandomWord(u64 r)
{
  const u32 high = (u32)(r >> 32);
  switch (r & 15)
  {
  case 0:
  case 1:
  case 2:
    return high & 7;
  case 3:
    return 0;
  case 4:
  case 5:
    return s_module->chunk_ranges[high % s_count].start;
  case 6:
  case 7:
  case 8:
  case 9:
    return 0x81000000u + (high & 0x7FFFFCu);
  case 10:
  case 11:
  case 12:
  {
    const float value = RandomFloat(Mix(r));
    u32 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
  }
  case 13:
    return (u32)(s32)(s16)high;
  case 14:
    return high & 0xFFFF;
  default:
    // The hardware's segment is only for the addresses a function writes in full.
    return (high >> 28) == 0xC ? high ^ 0x40000000u : high;
  }
}

static u32 MemoryWord(u32 page, u32 index)
{
  return __builtin_bswap32(
      RandomWord(Mix(s_seed ^ (((u64)page << 10) + index) * 0x100000001B3ull)));
}

// --- What the module asks of its host ---

static Event* AddEvent(EventKind kind, u32 address)
{
  static Event spare;
  Event* event = &spare;
  if (s_run->num_events < MAX_EVENTS)
    event = &s_run->events[s_run->num_events++];
  else
    s_invalid |= TOO_MANY_EVENTS;
  memset(event, 0, sizeof(*event));
  event->kind = kind;
  event->address = address;
  return event;
}

static void AddFifo(const u8* data, size_t size)
{
  for (size_t i = 0; i < size && s_run->fifo_size < MAX_FIFO; ++i)
    s_run->fifo[s_run->fifo_size++] = data[i];
}

static void FlushPipe(void)
{
  AddFifo(s_pipe, (size_t)(s_pipe_at - s_pipe));
  s_pipe_at = s_pipe;
}

static void HookFifoFlush(CPUState* cpu)
{
  FlushPipe();
}

static void CheckHardwareAddress(u32 ea)
{
  if (ea < 0xCC000000u || ea >= 0xCD010000u)
    s_invalid |= RANDOM_HARDWARE_ADDRESS;
}

static u64 HookRead(CPUState* cpu, u32 ea, u8 size)
{
  CheckHardwareAddress(ea);
  AddEvent(EVENT_READ, ea)->gpr[0] = size;
  return Mix(s_seed ^ ea ^ ((u64)s_run->num_events << 40)) >> (64 - 8 * size);
}

static void HookWrite(CPUState* cpu, u32 ea, u64 value, u8 size)
{
  CheckHardwareAddress(ea);
  if ((ea & 0xFFFFF000u) == 0xCC008000u)
  {
    const u64 swapped = __builtin_bswap64(value << (64 - 8 * size));
    FlushPipe();
    AddFifo((const u8*)&swapped, size);
    return;
  }
  Event* event = AddEvent(EVENT_WRITE, ea);
  event->gpr[0] = size;
  event->fpr[0] = value;
}

static u32 HookRead32(CPUState* cpu, u32 ea, u8 rid)
{
  return (u32)HookRead(cpu, ea, 4);
}

static void HookWrite32(CPUState* cpu, u32 ea, u32 value, u8 rid)
{
  HookWrite(cpu, ea, value, 4);
}

static void* HookPointer(CPUState* cpu, u32 ea, u32 size)
{
  return s_memory + ea;
}

static void HookInterpret(CPUState* cpu, u32 raw, u32 cia)
{
  AddEvent(EVENT_INTERPRET, cia);
  s_invalid |= INTERPRETED;
  cpu->pc = cia + 4;
}

static u32 HookSPRRead(CPUState* cpu, u16 spr, u32 cia)
{
  AddEvent(EVENT_SPR_READ, cia)->gpr[0] = spr;
  return (u32)Mix(s_seed ^ spr);
}

static void HookSPRWrite(CPUState* cpu, u16 spr, u32 value, u32 cia)
{
  Event* event = AddEvent(EVENT_SPR_WRITE, cia);
  event->gpr[0] = spr;
  event->gpr[1] = value;
}

static void HookCacheControl(CPUState* cpu, u8 operation, u32 ea, u32 cia)
{
}

static u32 HookAdvance(CPUState* cpu, u32 pc)
{
  s_invalid |= TIME_SLICE_OVER;
  return pc;
}

static bool HookSystemCall(CPUState* cpu, u32 cia)
{
  s_invalid |= SYSTEM_CALL;
  return true;
}

// Stands for the function a call goes to.
static CONVENTION u32 Stub(CPUState* cpu, u32 lr)
{
  Event* event = AddEvent(EVENT_CALL, lr);
  memcpy(event->gpr, &cpu->gpr[3], sizeof(event->gpr));
  memcpy(event->fpr, &cpu->fpr[1], sizeof(event->fpr));
  memcpy(event->ps1, &cpu->ps1[1], sizeof(event->ps1));
  u64 r = Mix(s_seed ^ lr ^ ((u64)++s_calls << 32));
  for (u32 i = 0; i < 13; ++i)
  {
    if (i != 1 && i != 2)
      cpu->gpr[i] = RandomWord(r = Mix(r));
  }
  for (u32 i = 0; i < 14; ++i)
  {
    cpu->fpr[i] = RandomFloat(r = Mix(r));
    cpu->ps1[i] = RandomFloat(r = Mix(r));
  }
  cpu->cr = (cpu->cr & 0x00FFF000u) | ((u32)Mix(r) & 0xFF000FFFu);
  cpu->ctr = (u32)r;
  cpu->xer = (u32)(r >> 32) & 0x20000000u;
  cpu->lr = cpu->pc = lr;
  return lr;
}

// --- The system ---

#define STACK_SIZE (64u << 20)

static void Serve(u64 host_address);

#if defined(_WIN32)
static _Noreturn void Stop(u32 why)
{
  s_invalid |= why;
  ExitThread(0);
}

static LONG CALLBACK HandleFault(EXCEPTION_POINTERS* info)
{
  const EXCEPTION_RECORD* const record = info->ExceptionRecord;
  if (record->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
    Stop(STACK_OVERFLOW);
  if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !s_run)
    return EXCEPTION_CONTINUE_SEARCH;
  Serve((u64)record->ExceptionInformation[1]);
  return EXCEPTION_CONTINUE_EXECUTION;
}

static void HandleFaults(void)
{
  AddVectoredExceptionHandler(1, HandleFault);
}

static u8* Reserve(u64 size)
{
  return VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_READWRITE);
}

static bool Commit(u8* page)
{
  return VirtualAlloc(page, PAGE, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

static void Decommit(u8* page)
{
  VirtualFree(page, PAGE, MEM_DECOMMIT);
}

static DWORD WINAPI Thread(void* run)
{
  ((void (*)(void))run)();
  return 0;
}

// A thread of its own: runaway recursion ends it, not the program.
static void RunAlone(void (*run)(void))
{
  const HANDLE thread =
      CreateThread(NULL, STACK_SIZE, Thread, (void*)run, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  WaitForSingleObject(thread, INFINITE);
  CloseHandle(thread);
}

static void* OpenLibrary(const char* path)
{
  return (void*)LoadLibraryA(path);
}

static void* FindSymbol(void* library, const char* name)
{
  return (void*)GetProcAddress((HMODULE)library, name);
}

static _Noreturn void Exit(int code)
{
  ExitProcess((UINT)code);
}
#else
static sigjmp_buf s_stop;
static const u8* s_stack_end;

static _Noreturn void Stop(u32 why)
{
  s_invalid |= why;
  siglongjmp(s_stop, 1);
}

#if defined(__aarch64__)
static void ServeOnce(u64 host_address)
{
  for (u32 i = 0; i < s_run->num_pages; ++i)
  {
    if (host_address - (u64)s_run->pages[i].host < PAGE)
      return;
  }
  Serve(host_address);
}

// Makes the access as the core does (StaticRecompCore_Fast.cpp), instead of the instruction.
static bool Emulate(mcontext_t* context)
{
  Arm64Access access;
  u64 regs[31];
  u64 sp = context->sp;
  memcpy(regs, context->regs, sizeof(regs));
  if (!DecodeArm64Access(*(const u32*)context->pc, regs, sp, &access))
    return false;
  ServeOnce(access.address);
  ServeOnce(access.address + access.size - 1);
  struct fpsimd_context* vectors = (struct fpsimd_context*)context->__reserved;
  while (vectors->head.magic != FPSIMD_MAGIC)
    vectors = (struct fpsimd_context*)((u8*)vectors + vectors->head.size);
  u64 value = 0;
  if (access.write)
  {
    value = Arm64StoredValue(&access, regs, (const u64*)vectors->vregs);
    memcpy((void*)access.address, &value, access.size);
  }
  else
  {
    memcpy(&value, (const void*)access.address, access.size);
  }
  FinishArm64Access(&access, value, regs, &sp, (u64*)vectors->vregs);
  memcpy(context->regs, regs, sizeof(regs));
  context->sp = sp;
  context->pc += 4;
  return true;
}
#endif

static void HandleFault(int signal_number, siginfo_t* info, void* context)
{
  const u8* const address = info->si_addr;
  if (!s_run)
    _exit(3);
  if (address >= s_stack_end - 0x10000 && address < s_stack_end + 0x10000)
    Stop(STACK_OVERFLOW);
#if defined(__aarch64__)
  if (s_run == &s_runs[1] && (u64)address - (u64)s_memory < 0x100000000ull)
  {
    if (!Emulate(&((ucontext_t*)context)->uc_mcontext))
      Stop(UNKNOWN_INSTRUCTION);
    return;
  }
#endif
  Serve((u64)address);
}

static void HandleFaults(void)
{
  // On a stack of its own, for when the other is full.
  static u8 stack[0x10000];
  const stack_t signal_stack = {.ss_sp = stack, .ss_size = sizeof(stack)};
  sigaltstack(&signal_stack, NULL);
  struct sigaction action = {0};
  action.sa_sigaction = HandleFault;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigaction(SIGSEGV, &action, NULL);
  sigaction(SIGBUS, &action, NULL);
}

static u8* Reserve(u64 size)
{
  void* const space =
      mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return space == MAP_FAILED ? NULL : space;
}

static bool Commit(u8* page)
{
  return mprotect(page, PAGE, PROT_READ | PROT_WRITE) == 0;
}

static void Decommit(u8* page)
{
  mmap(page, PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}

static void RunAlone(void (*run)(void))
{
  if (sigsetjmp(s_stop, 1) == 0)
    run();
}

static void* OpenLibrary(const char* path)
{
  return dlopen(path, RTLD_NOW);
}

static void* FindSymbol(void* library, const char* name)
{
  return dlsym(library, name);
}

static _Noreturn void Exit(int code)
{
  _exit(code);
}
#endif

// An access to a page that is not there yet, or to none.
static void Serve(u64 host_address)
{
  const u64 offset = host_address - (u64)s_memory + GUARD;
  if (offset >= 0x100000000ull + 2 * GUARD)
    Stop(CRASH);
  const s64 address = (s64)(offset - GUARD);
  if (address < 0 || address >= 0x100000000ll)
    s_invalid |= OUTSIDE_MEMORY;  // the guest's address space wraps around, this one does not
  else if ((address >> 28) == 0xC)
    s_invalid |= RANDOM_HARDWARE_ADDRESS;
  if (s_run->num_pages >= MAX_PAGES)
    Stop(TOO_MANY_PAGES);
  u8* const host = s_memory + (address & ~(s64)(PAGE - 1));
  if (!Commit(host))
  {
    fprintf(stderr, "out of memory\n");
    Exit(1);
  }
  PageCopy* const page = &s_run->pages[s_run->num_pages++];
  page->number = (u32)(address >> 12) & 0xFFFFFu;
  page->host = host;
  for (u32 i = 0; i < PAGE / 4; ++i)
    ((u32*)host)[i] = MemoryWord(page->number, i);
}

// --- One run ---

static Function s_entry;

static void RunEntry(void)
{
  CPUState* const cpu = &s_run->cpu;
  s_module->on_state_loaded(cpu);
#if defined(__x86_64__)
  // Dolphin's mode (Common/x64FPURoundMode.cpp): results too small become zero with FPSCR[NI].
  __builtin_ia32_ldmxcsr(0x1F80u | ((cpu->fpscr & 4u) != 0 ? 0x8000u : 0u));
#endif
  s_run->pc = s_entry(cpu, RETURN_ADDRESS);
}

static void RunCopy(bool fast, u32 function, const CPUState* start)
{
  Function* const table = (Function*)s_code->table;
  s_run = &s_runs[fast];
  s_run->num_events = s_run->num_pages = s_run->fifo_size = 0;
  s_run->cpu = *start;
  s_run->pc = 0;
  s_invalid = 0;
  s_calls = 0;
  s_pipe_at = s_pipe;
  s_code->host->slice = start->downcount;
  for (u32 i = 0; i < s_count; ++i)
  {
    if (s_deep || s_helper[i])
      table[i] = (Function)(fast && s_code->fast[i] ? s_code->fast[i] : s_code->checked[i]);
    else
      table[i] = Stub;
  }
  s_entry = (Function)(fast ? s_code->fast[function] : s_code->checked[function]);
  RunAlone(RunEntry);
  FlushPipe();
  if (s_run->cpu.downcount <= 0)
    s_invalid |= TIME_SLICE_OVER;
  if (s_run->cpu.exception != 0)
    s_invalid |= EXCEPTION;
  s_run->invalid = s_invalid;
  for (u32 i = 0; i < s_run->num_pages; ++i)
  {
    PageCopy* const page = &s_run->pages[i];
    memcpy(page->data, page->host, PAGE);
    Decommit(page->host);
  }
  s_run = NULL;
}

// --- The comparison (like the JITs, the fast copies do not keep the sign and payload of NaNs) ---

static char s_difference[256];
#define LL(value) ((unsigned long long)(value))
#define DIFFERENT(...) (snprintf(s_difference, sizeof(s_difference), __VA_ARGS__), true)

static bool IsNaN32(u32 bits)
{
  return (bits & 0x7FFFFFFFu) > 0x7F800000u;
}

static bool IsNaN64(u64 bits)
{
  return (bits & 0x7FFFFFFFFFFFFFFFull) > 0x7FF0000000000000ull;
}

static bool Same32(u32 a, u32 b)
{
  return a == b || (IsNaN32(a) && IsNaN32(b));
}

static bool Same64(u64 a, u64 b)
{
  return a == b || (IsNaN64(a) && IsNaN64(b));
}

// Whether both have a NaN over the byte `at`, where they differ: random pointers are not aligned.
static bool InNaN(const u8* x, const u8* y, u32 at, u32 size)
{
  for (u32 start = at < 7 ? 0 : at - 7; start <= at; ++start)
  {
    u32 a, b;
    u64 c, d;
    if (start + 3 >= at && start + sizeof(a) <= size)
    {
      memcpy(&a, x + start, sizeof(a));
      memcpy(&b, y + start, sizeof(b));
      if (IsNaN32(__builtin_bswap32(a)) && IsNaN32(__builtin_bswap32(b)))
        return true;
    }
    if (start + sizeof(c) <= size)
    {
      memcpy(&c, x + start, sizeof(c));
      memcpy(&d, y + start, sizeof(d));
      if (IsNaN64(__builtin_bswap64(c)) && IsNaN64(__builtin_bswap64(d)))
        return true;
    }
  }
  return false;
}

static bool CompareCalls(u32 function)
{
  const Run* const a = &s_runs[0];
  const Run* const b = &s_runs[1];
  for (u32 i = 0; i < a->num_events || i < b->num_events; ++i)
  {
    const Event* const x = &a->events[i];
    const Event* const y = &b->events[i];
    if (i >= a->num_events || i >= b->num_events || x->kind != y->kind || x->address != y->address)
    {
      return DIFFERENT("event %u: kind %d at %08X, fast kind %d at %08X", i,
                       i < a->num_events ? (int)x->kind : -1, i < a->num_events ? x->address : 0,
                       i < b->num_events ? (int)y->kind : -1, i < b->num_events ? y->address : 0);
    }
    if (x->kind != EVENT_CALL)
    {
      if (memcmp(x->gpr, y->gpr, sizeof(x->gpr)) || memcmp(x->fpr, y->fpr, sizeof(x->fpr)))
        return DIFFERENT("event %u: hardware access at %08X", i, x->address);
      continue;
    }
    Mask mask = {0, 0, 0};
    if (x->address == RETURN_ADDRESS)
    {
      mask = s_tail_masks[function];
    }
    else
    {
      u32 low = 0, high = s_num_sites;
      while (low < high)
      {
        const u32 middle = (low + high) / 2;
        if (s_sites[middle] < x->address)
          low = middle + 1;
        else
          high = middle;
      }
      if (low < s_num_sites && s_sites[low] == x->address)
        mask = s_site_masks[low];
    }
    for (u32 r = 0; r < 8; ++r)
    {
      const u32 call = x->address - 4;
      if ((mask.gpr >> (r + 3) & 1) && !Same32(x->gpr[r], y->gpr[r]))
        return DIFFERENT("call at %08X: r%u %08X, fast %08X", call, r + 3, x->gpr[r], y->gpr[r]);
      if ((mask.fpr >> (r + 1) & 1) && !Same64(x->fpr[r], y->fpr[r]))
        return DIFFERENT("call at %08X: f%u %016llX, fast %016llX", call, r + 1, LL(x->fpr[r]),
                         LL(y->fpr[r]));
      if ((mask.ps1 >> (r + 1) & 1) && !Same64(x->ps1[r], y->ps1[r]))
        return DIFFERENT("call at %08X: ps1 of f%u %016llX, fast %016llX", call, r + 1,
                         LL(x->ps1[r]), LL(y->ps1[r]));
    }
  }
  return false;
}

static const PageCopy* FindPage(const Run* run, u32 number)
{
  for (u32 i = 0; i < run->num_pages; ++i)
  {
    if (run->pages[i].number == number)
      return &run->pages[i];
  }
  return NULL;
}

static bool CompareMemory(void)
{
  static u32 fresh[PAGE / 4];
  for (u32 w = 0; w < 2; ++w)
  {
    for (u32 k = 0; k < s_runs[w].num_pages; ++k)
    {
      const u32 number = s_runs[w].pages[k].number;
      const PageCopy* const pages[2] = {FindPage(&s_runs[0], number), FindPage(&s_runs[1], number)};
      if (!pages[0] || !pages[1])
      {
        for (u32 i = 0; i < PAGE / 4; ++i)
          fresh[i] = MemoryWord(number, i);
      }
      const u32* const x = pages[0] ? pages[0]->data : fresh;
      const u32* const y = pages[1] ? pages[1]->data : fresh;
      for (u32 i = 0; i < PAGE / 4; ++i)
      {
        if (x[i] == y[i])
          continue;
        const u32 ea = (number << 12) + i * 4;
        const u32 u = __builtin_bswap32(x[i]);
        const u32 v = __builtin_bswap32(y[i]);
        // The callees' frames hold registers nothing reads any more.
        if (s_deep && ea < STACK && ea > STACK - 0x10000)
          continue;
        bool same = true;
        for (u32 at = i * 4; at < i * 4 + 4; ++at)
        {
          if (((const u8*)x)[at] != ((const u8*)y)[at])
            same = same && InNaN((const u8*)x, (const u8*)y, at, PAGE);
        }
        if (same)
          continue;
        return DIFFERENT("memory at %08X: %08X, fast %08X", ea, u, v);
      }
    }
  }
  return false;
}

static bool Compare(u32 function, const CPUState* start)
{
  const Run* const a = &s_runs[0];
  const Run* const b = &s_runs[1];
  if (CompareCalls(function))
    return true;
  if (((a->pc ^ b->pc) & ~3u) != 0)
    return DIFFERENT("goes to %08X, fast %08X", a->pc, b->pc);
  if (a->fifo_size != b->fifo_size)
    return DIFFERENT("%u bytes to the gather pipe, fast %u", a->fifo_size, b->fifo_size);
  for (u32 i = 0; i < a->fifo_size; ++i)
  {
    // 8: GXSetFog puts the sign of its floats at bit 19 of a register.
    if (a->fifo[i] != b->fifo[i] && (a->fifo[i] ^ b->fifo[i]) != 8 &&
        !InNaN(a->fifo, b->fifo, i, a->fifo_size))
    {
      return DIFFERENT("gather pipe, byte %u: %02X, fast %02X", i, a->fifo[i], b->fifo[i]);
    }
  }
  if (CompareMemory())
    return true;
  if (a->pc == RETURN_ADDRESS)
  {
    const Mask mask = s_return_masks[function];
    for (u32 r = 0; r < 32; ++r)
    {
      if ((mask.gpr >> r & 1) && !Same32(a->cpu.gpr[r], b->cpu.gpr[r]))
        return DIFFERENT("returns r%u %08X, fast %08X", r, a->cpu.gpr[r], b->cpu.gpr[r]);
      u64 x[2], y[2];
      memcpy(&x[0], &a->cpu.fpr[r], sizeof(u64));
      memcpy(&y[0], &b->cpu.fpr[r], sizeof(u64));
      memcpy(&x[1], &a->cpu.ps1[r], sizeof(u64));
      memcpy(&y[1], &b->cpu.ps1[r], sizeof(u64));
      if ((mask.fpr >> r & 1) && !Same64(x[0], y[0]))
        return DIFFERENT("returns f%u %016llX, fast %016llX", r, LL(x[0]), LL(y[0]));
      if ((mask.ps1 >> r & 1) && !Same64(x[1], y[1]))
        return DIFFERENT("returns ps1 of f%u %016llX, fast %016llX", r, LL(x[1]), LL(y[1]));
    }
  }
  if (a->cpu.downcount != b->cpu.downcount)
    return DIFFERENT("%d cycles, fast %d", (int)(start->downcount - a->cpu.downcount),
                     (int)(start->downcount - b->cpu.downcount));
  return false;
}

// --- Setup ---

static bool ReadSites(const char* path)
{
  FILE* const file = fopen(path, "r");
  u32 count = 0;
  if (!file || fscanf(file, "%u", &count) != 1 || count != s_count)
    return false;
  s_helper = calloc(count, sizeof(*s_helper));
  s_return_masks = calloc(count, sizeof(Mask));
  s_tail_masks = calloc(count, sizeof(Mask));
  for (u32 i = 0; i < count; ++i)
  {
    u32 address, helper;
    Mask* const r = &s_return_masks[i];
    Mask* const t = &s_tail_masks[i];
    if (fscanf(file, "%x %u %x %x %x %x %x %x", &address, &helper, &r->gpr, &r->fpr, &r->ps1,
               &t->gpr, &t->fpr, &t->ps1) != 8 ||
        address != s_module->chunk_ranges[i].start)
      return false;
    s_helper[i] = helper != 0;
  }
  if (fscanf(file, "%u", &s_num_sites) != 1)
    return false;
  s_sites = calloc(s_num_sites, sizeof(u32));
  s_site_masks = calloc(s_num_sites, sizeof(Mask));
  for (u32 i = 0; i < s_num_sites; ++i)
  {
    Mask* const m = &s_site_masks[i];
    if (fscanf(file, "%x %x %x %x", &s_sites[i], &m->gpr, &m->fpr, &m->ps1) != 4)
      return false;
  }
  fclose(file);
  return true;
}

static void InitState(CPUState* cpu)
{
  cpu->external_read = HookRead;
  cpu->external_write = HookWrite;
  cpu->external_read32 = HookRead32;
  cpu->external_write32 = HookWrite32;
  cpu->external_pointer = HookPointer;
  cpu->instruction_fallback = HookInterpret;
  cpu->spr_read = HookSPRRead;
  cpu->spr_write = HookSPRWrite;
  cpu->cache_control = HookCacheControl;
  cpu->ram = s_memory + 0x80000000ull;
  cpu->ram_size = 0x01800000;
  cpu->msr = PPC_MSR_FP | PPC_MSR_EE | PPC_MSR_ME | PPC_MSR_IR | PPC_MSR_DR | PPC_MSR_RI;
  cpu->hid2 = PPC_HID2_LSQE | PPC_HID2_PSE | PPC_HID2_LCE;
  // The checked copies reach the same address space, except the hardware's segment.
  for (u32 i = 0; i < 16; ++i)
  {
    u8* const base = i == 0xC ? NULL : s_memory + ((u64)i << 28);
    const u32 limit = i == 0xC ? 0 : 0x0FFFFFF8u;
    gx_mem_segment_set(&cpu->mem_read_seg[i], base, limit);
    gx_mem_segment_set(&cpu->mem_write_seg[i], base, limit);
  }
  gx_mem_segments_publish(cpu);
  static const u32 QUANTIZERS[8] = {0,          0,          0x00040004, 0x00050005,
                                    0x00060006, 0x00070007, 0x0A060A06, 0x08070807};
  memcpy(cpu->gqr, QUANTIZERS, sizeof(QUANTIZERS));
}

static void RandomizeState(CPUState* cpu, u32 function, u32 run)
{
  u64 r = s_seed;
  for (u32 i = 0; i < 32; ++i)
  {
    cpu->gpr[i] = RandomWord(r = Mix(r));
    if (i >= 3 && i <= 5 && run % 3 != 2)  // the first arguments: mostly pointers
      cpu->gpr[i] = 0x81000000u + ((u32)(r >> 32) & 0x7FFFFCu);
    cpu->fpr[i] = RandomFloat(r = Mix(r));
    cpu->ps1[i] = RandomFloat(r = Mix(r));
  }
  cpu->gpr[1] = STACK;
  cpu->gpr[2] = 0x80410000u;
  cpu->gpr[13] = 0x80400000u;
  cpu->cr = (u32)Mix(r) & 0xEEEEEEEEu;
  cpu->ctr = 5;
  cpu->lr = RETURN_ADDRESS;
  cpu->pc = s_module->chunk_ranges[function].start;
  cpu->timebase = 0x123456789Aull;
  cpu->downcount = SLICE;
}

static int CompareAll(int argc, char** argv)
{
  void* const library = OpenLibrary(argv[1]);
  if (!library)
    return fprintf(stderr, "%s does not load\n", argv[1]), 1;
  const StaticRecompGetFastCodeFn get_fast_code =
      (StaticRecompGetFastCodeFn)FindSymbol(library, STATICRECOMP_GET_FAST_CODE_SYMBOL);
  if (!get_fast_code)
    return fprintf(stderr, "this module has no fast copies\n"), 1;
  s_module = ((StaticRecompGetModuleFn)FindSymbol(library, STATICRECOMP_GET_MODULE_SYMBOL))();
  s_code = get_fast_code();
  s_count = s_code->num_chunks;
  if (!ReadSites(argv[2]))
    return fprintf(stderr, "%s is not this module's\n", argv[2]), 1;
  u8* const states = malloc(s_count);
  memset(states, STATICRECOMP_CHUNK_VERIFIED, s_count);
  ((StaticRecompSetChunkStatesFn)FindSymbol(library, STATICRECOMP_SET_CHUNK_STATES_SYMBOL))(
      states, s_count);

  u8* const space = Reserve(0x100000000ull + 2 * GUARD);
  if (!space)
    return fprintf(stderr, "no address space\n"), 1;
  s_memory = space + GUARD;
  *s_code->memory = s_memory;
  HandleFaults();
  for (u32 i = 0; i < 2; ++i)
  {
    s_runs[i].events = malloc(MAX_EVENTS * sizeof(Event));
    s_runs[i].pages = malloc(MAX_PAGES * sizeof(PageCopy));
    s_runs[i].fifo = malloc(MAX_FIFO);
  }
  const GXVHost host = {.fifo = &s_pipe_at,
                        .fifo_full = s_pipe + 128,
                        .fifo_flush = HookFifoFlush,
                        .exceptions = &s_no_exceptions,
                        .advance = HookAdvance,
                        .system_call = HookSystemCall,
                        .code_first = 0xF0000000u};
  *s_code->host = host;
  static CPUState initial;
  InitState(&initial);

  const u32 runs = (u32)atoi(argv[3]);
  const u32 last = (u32)atoi(argv[5]);
  s_deep = argc > 6;
  u32 tested = 0, compared = 0;
  for (u32 i = (u32)atoi(argv[4]); i <= last && i < s_count; ++i)
  {
    if (!s_code->fast[i])
      continue;
    ++tested;
    u32 same = 0, different = 0;
    char first[sizeof(s_difference)] = "";
    for (u32 r = 0; r < runs; ++r)
    {
      s_seed = Mix(((u64)i << 20) + r);
      CPUState start = initial;
      // Without FPSCR[NI]: numbers that are no floats, but went through a float register, stay.
      RandomizeState(&start, i, r);
      RunCopy(false, i, &start);
      if (s_runs[0].invalid != 0)
        continue;
      RunCopy(true, i, &start);
      if ((s_runs[1].invalid & (OUTSIDE_MEMORY | RANDOM_HARDWARE_ADDRESS)) != 0)
        continue;
      const bool ended = s_runs[1].invalid == 0;
      if (ended && !Compare(i, &start))
      {
        ++same;
        continue;
      }
      if (!ended)
        snprintf(s_difference, sizeof(s_difference), "the fast copy did not end (%u)",
                 s_runs[1].invalid);
      if (different++ == 0)
        memcpy(first, s_difference, sizeof(first));
    }
    compared += same + different != 0;
    if (different != 0)
    {
      printf("%u %08X: %u of %u runs: %s\n", i, s_module->chunk_ranges[i].start, different,
             same + different, first);
    }
  }
  printf("tested %u compared %u\n", tested, compared);
  return 0;
}

#if !defined(_WIN32)
static int s_argc;
static char** s_argv;

static void* Main(void* stack)
{
  s_stack_end = stack;
  const int code = CompareAll(s_argc, s_argv);
  fflush(stdout);
  Exit(code);
}
#endif

int main(int argc, char** argv)
{
  if (argc < 6)
    return 2;
#if defined(_WIN32)
  const int code = CompareAll(argc, argv);
  fflush(stdout);
  Exit(code);
#else
  s_argc = argc;
  s_argv = argv;
  void* const stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  mprotect(stack, 0x10000, PROT_NONE);
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstack(&attributes, (u8*)stack + 0x10000, STACK_SIZE - 0x10000);
  pthread_t thread;
  if (stack == MAP_FAILED || pthread_create(&thread, &attributes, Main, stack) != 0)
    return 1;
  pthread_join(thread, NULL);
  return 1;
#endif
}
