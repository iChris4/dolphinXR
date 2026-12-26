// SPDX-License-Identifier: GPL-3.0-or-later
/* DolphinXR: what the host gives to a module with fast copies (core/cpu_direct.h). The host fills it
 * before any guest code runs. */
#ifndef GXRUNTIME_CPU_HOST_H
#define GXRUNTIME_CPU_HOST_H

#include "core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GXVHost {
    /* The write-gather pipe: where its next byte goes, and the address from which it has a burst to
     * send, which fifo_flush does. */
    u8** fifo;
    const u8* fifo_full;
    void (*fifo_flush)(CPUState* cpu);
    /* The host's pending exceptions: enabling interrupts gives them the hand. */
    const u32* exceptions;
    /* What cpu->downcount (the cycles left in the time slice) was when cpu->timebase was read. */
    s64 slice;
    /* The time slice is over at `pc`, with the guest's state in cpu: runs the host's events and starts
     * the next one. 0: go on. Else the state in cpu is another one, or the host wants the hand, and the
     * guest goes on at the address returned. */
    u32 (*advance)(CPUState* cpu, u32 pc);
    /* The system call at `cia`. True: its handler ran, and wrote r9 and r10. False: nothing was done. */
    bool (*system_call)(CPUState* cpu, u32 cia);
    /* A data cache instruction outside of [code_first, code_first + code_span] does nothing. */
    u32 code_first;
    u32 code_span;
} GXVHost;

#ifdef __cplusplus
}
#endif

#endif /* GXRUNTIME_CPU_HOST_H */
