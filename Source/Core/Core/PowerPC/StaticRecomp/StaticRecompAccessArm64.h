// DolphinXR: the instructions that access the guest's memory in the fast copies of a module's
// functions, on arm64: what they are, and what they do. Plain C, with the integer types of its
// includer: Tools/StaticRecomp/compare-copies tests it on a game's whole code.
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string.h>

// The C compiler makes one load or store of one register, or of one lane of a vector register, of
// each volatile access of GXRuntime's cpu_direct.h.
typedef struct
{
  u64 address;
  u8 size;  // in bytes
  u8 reg;
  bool write;
  bool vector;
  bool keeps_others;  // a load of one lane: the others stay
  u8 lane;            // in bytes from the start of the vector register
  u8 copies;          // of the value in the vector register
  u8 sign_extend_to;  // in bytes, 0: zero-extended
  bool updates_base;
  u8 base_reg;
  u64 base_after;
} Arm64Access;

// `regs`: x0 to x30. False: another instruction.
static inline bool DecodeArm64Access(u32 code, const u64* regs, u64 sp, Arm64Access* access)
{
  memset(access, 0, sizeof(*access));
  const u32 base_reg = (code >> 5) & 31;
  const u32 offset_reg = (code >> 16) & 31;
  const u64 base = base_reg == 31 ? sp : regs[base_reg];
  const u64 offset = offset_reg == 31 ? 0 : regs[offset_reg];
  access->address = base;
  access->reg = (u8)(code & 31);
  access->base_reg = (u8)base_reg;
  access->copies = 1;

  // LD1, ST1 (one lane) and LD1R.
  if ((code & 0xBF000000u) == 0x0D000000u)
  {
    const u32 kind = (code >> 13) & 7;
    const u32 size_field = (code >> 10) & 3;
    const u32 index = ((code >> 30) & 1) << 3 | ((code >> 12) & 1) << 2 | size_field;
    const bool post_index = (code & 0x00800000u) != 0;
    access->vector = true;
    access->write = (code & 0x00400000u) == 0;
    access->keeps_others = !access->write;
    if ((code & 0x00200000u) != 0 || (!post_index && offset_reg != 0))
      return false;
    if (kind == 0)
    {
      access->size = 1;
      access->lane = (u8)index;
    }
    else if (kind == 2 && (size_field & 1) == 0)
    {
      access->size = 2;
      access->lane = (u8)index;
    }
    else if (kind == 4 && size_field == 0)
    {
      access->size = 4;
      access->lane = (u8)index;
    }
    else if (kind == 4 && size_field == 1 && (index & 4) == 0)
    {
      access->size = 8;
      access->lane = (u8)(index & 8);
    }
    else if (kind == 6 && !access->write && (index & 4) == 0)
    {
      access->size = (u8)(1u << size_field);
      access->copies = (u8)(((index & 8) != 0 ? 16 : 8) / access->size);
      access->keeps_others = false;
    }
    else
    {
      return false;
    }
    access->updates_base = post_index;
    access->base_after = base + (offset_reg == 31 ? access->size : offset);
    return true;
  }

  // LDR, STR, and those of 8 and 16 bits.
  if ((code & 0x3A000000u) != 0x38000000u)
    return false;
  const u32 log2_size = code >> 30;
  const u32 operation = (code >> 22) & 3;
  access->size = (u8)(1u << log2_size);
  access->vector = (code & 0x04000000u) != 0;
  access->write = operation == 0;
  if (operation >= 2)
  {
    // Vectors of 16 bytes, prefetches, and what is no instruction.
    if (access->vector || log2_size == 3 || (operation == 3 && log2_size == 2))
      return false;
    access->sign_extend_to = operation == 2 ? 8 : 4;
  }
  if ((code & 0x01000000u) != 0)
  {
    access->address = base + ((u64)((code >> 10) & 0xFFF) << log2_size);
    return true;
  }
  const u32 mode = (code >> 10) & 3;
  if ((code & 0x00200000u) == 0)
  {
    const u64 displacement = (u64)(s64)((s32)(code << 11) >> 23);
    if (mode == 2)
      return false;
    if (mode != 1)
      access->address = base + displacement;
    access->updates_base = mode != 0;
    access->base_after = base + displacement;
    return true;
  }
  const u32 extension = (code >> 13) & 7;
  if (mode != 2 || (extension & 2) == 0)
    return false;
  const u64 extended = extension == 2 ? (u64)(u32)offset :
                       extension == 6 ? (u64)(s64)(s32)(u32)offset :
                                        offset;
  access->address = base + (extended << ((code & 0x1000u) != 0 ? log2_size : 0));
  return true;
}

// What a store writes, as the bytes are in memory. `vectors`: q0 to q31.
static inline u64 Arm64StoredValue(const Arm64Access* access, const u64* regs, const u64* vectors)
{
  u64 value = 0;
  if (access->vector)
    memcpy(&value, (const u8*)(vectors + 2 * access->reg) + access->lane, access->size);
  else if (access->reg != 31)
    memcpy(&value, &regs[access->reg], access->size);
  return value;
}

// The registers after the access. `loaded`: what a load read, as the bytes are in memory.
static inline void FinishArm64Access(const Arm64Access* access, u64 loaded, u64* regs, u64* sp,
                                     u64* vectors)
{
  if (!access->write && access->vector)
  {
    u8* const vector = (u8*)(vectors + 2 * access->reg);
    if (!access->keeps_others)
      memset(vector, 0, 16);
    for (u32 i = 0; i < access->copies; ++i)
      memcpy(vector + access->lane + i * access->size, &loaded, access->size);
  }
  else if (!access->write && access->reg != 31)
  {
    const u32 unused_bits = 64 - 8 * access->size;
    u64 value = (loaded << unused_bits) >> unused_bits;
    if (access->sign_extend_to != 0)
      value = (u64)((s64)(loaded << unused_bits) >> unused_bits);
    if (access->sign_extend_to == 4)
      value = (u32)value;
    regs[access->reg] = value;
  }
  if (access->updates_base)
    *(access->base_reg == 31 ? sp : &regs[access->base_reg]) = access->base_after;
}
