// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Kernel memory: partitions, memory blocks, and fixed and variable pools (FPL, VPL, TLSPL).
 * Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: the pools and their waits (#2146) */

HleMemoryBlock s_memory_blocks[HLE_MAX_MEMORY_BLOCKS];

static uint32_t h_SetCompiledSdkVersion(CpuState *s) { return sr_sdkver_set(&g_sdk_version, A0); }
/* sceKernelGetCompiledSdkVersion(void): the number the last Set call stored. PSPAutotests
 * tests/misc/sdkver.expected (rev 49ed32cd, recorded on a PSP) reads it back after every Set variant. */
static uint32_t h_GetCompiledSdkVersion(CpuState *s) { (void)s; return sr_sdkver_get(&g_sdk_version); }
/* sceKernelDevkitVersion (0x3fc9ae6a) returns the devkit version word of the modelled firmware. The
 * value is the single SR_PSP_FIRMWARE_DEVKIT_VERSION in sdkver.h. PSP-3000 6.61 oracle 2026-10-15,
 * record PSP-SYSTEM-001 (case model-profile), measured 0x06060110. */
static uint32_t h_KernelDevkitVersion(CpuState *s) { (void)s; return SR_PSP_FIRMWARE_DEVKIT_VERSION; }
#define HLE_KERNEL_ERROR_ILLEGAL_MEMBLOCKTYPE 0x800200d8u /* SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCKTYPE */
#define HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED 0x800200d9u /* SCE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED */
#define HLE_KERNEL_ERROR_ILLEGAL_PARTITION 0x800200d6u /* SCE_KERNEL_ERROR_ILLEGAL_PARTITION */
#define HLE_KERNEL_ERROR_ERROR 0x80020001u          /* SCE_KERNEL_ERROR_ERROR */
#define HLE_KERNEL_ERROR_ILLEGAL_ARGUMENT 0x800200d2u /* SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT */

/* SR_ALLOC_TRACE, read once (the alloc_block trace switch): per-call partition and FPL lines. */
static int pool_trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SR_ALLOC_TRACE") != NULL;
    return on;
}

/* A block name: every byte up to its NUL, at most max - 1 of them, must be readable; a longer
 * readable name is kept truncated, as h_CreateEventFlag keeps one. 0 when a byte is unreadable. */
static int memory_block_name(uint32_t addr, char *out, int max) {
    out[0] = '\0';
    for (int i = 0; i < max - 1; i++) {
        uint32_t cur = 0;
        if (!sr_size_add_ok(addr, (uint32_t)i, &cur) || !sr_guest_span_readable(cur, 1u)) {
            out[0] = '\0';
            return 0;
        }
        out[i] = (char)MEM_R8(cur);
        if (!out[i]) return 1;
    }
    out[max - 1] = '\0';
    return 1;
}

/* SysMemUserForUser */
/* Partition 5 is the 4 MiB volatile region [0x08400000, 0x08800000), the memory
 * sceKernelVolatileMemLock hands out (#1383). It has its own allocator, measured on a PSP by
 * pspautotests tests/sysmem/volatile.expected at f573fe8c9122a8ff5db4f030d74557bed644b4e0:
 * Low (0) blocks start at 0x08400000 and High (1) blocks end at 0x08800000 (a 0x100-byte block
 * at 0x087fff00); sizes round up to 0x100 bytes and the whole 4 MiB can be allocated (0x3fff00
 * beside a 0x100 block, and no more); an Addr (2) block lies exactly at its address inside the
 * region (0x08500000), anything else is MEMBLOCK_ALLOC_FAILED, as is size 0 or 0xFFFFFFFF; the
 * aligned types (3 Low, 4 High) take the alignment in the address argument, which must be a
 * power of two (0, 3, 6 and 0xFFFFFFFF are ILLEGAL_ALIGNMENT_SIZE), and a High block aligned to
 * 0x200, 0x400 or 0x800 ends below the top on that boundary; any other type is
 * ILLEGAL_MEMBLOCKTYPE, which wins over a NULL name and a zero size. The allocations do not
 * depend on the volatile lock: pspautotests allocates partition 5 with the lock free and creates
 * pools there while holding it. */
/* Every live partition block is recorded in a host table (hle_internal.h HLE_MAX_PARTITION_BLOCKS).
 * A request past it is not a PSP refusal: how many blocks a PSP allows and what it answers past
 * that are not measured, and Gran Turismo kept retrying a refused block behind a dark screen
 * (#4614). So the request stops the run by name. */
static uint32_t memory_block_records_full_stop(const char *import_name) {
    return hle_unmodelled_stop(import_name, "with %d partition blocks live, the most this runtime "
                               "records", HLE_MAX_PARTITION_BLOCKS);
}

#define VOLATILE_PART_ID   5u
#define VOLATILE_PART_BASE 0x08400000u
#define VOLATILE_PART_END  0x08800000u
#define HLE_KERNEL_ERROR_ILLEGAL_ALIGNMENT_SIZE 0x800200e4u /* SCE_KERNEL_ERROR_ILLEGAL_ALIGNMENT_SIZE */

/* 1 when [addr, addr + size) lies in the region and overlaps no live partition-5 block. */
static int volatile_part_range_free(uint64_t addr, uint64_t size) {
    if (addr < VOLATILE_PART_BASE || addr + size > VOLATILE_PART_END) return 0;
    for (int i = 0; i < s_nblocks; i++) {
        const Block *b = &s_blocks[i];
        if (b->uid && b->part5 && addr < (uint64_t)b->addr + b->slot_size && b->addr < addr + size)
            return 0;
    }
    return 1;
}

/* A partition-5 block of `size` bytes (type 0-4, `arg` the address or alignment): its UID, or
 * the measured refusal. A Low block's best start is the region's base or the end of a live
 * block, a High block's best end the region's top or the start of one, each moved to the
 * alignment; the lowest (or highest) of those that is free wins. */
static uint32_t volatile_part_alloc(uint32_t type, uint32_t size, uint32_t arg) {
    if (size == 0u || size > UINT32_MAX - 0xffu) return HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED;
    uint64_t slot_size = (size + 0xffu) & ~0xffu, align = 0x100u;
    if (type == 3u || type == 4u) {
        if (arg == 0u || (arg & (arg - 1u)) != 0u) return HLE_KERNEL_ERROR_ILLEGAL_ALIGNMENT_SIZE;
        if (arg > align) align = arg;
    }
    int slot = -1;
    for (int i = 0; i < s_nblocks; i++)
        if (s_blocks[i].uid == 0u) { slot = i; break; }
    if (slot < 0) {
        if (s_nblocks >= HLE_MAX_PARTITION_BLOCKS)
            return memory_block_records_full_stop("sceKernelAllocPartitionMemory");
        slot = s_nblocks;
    }
    int found = 0;
    uint64_t addr = 0u;
    if (type == 2u) {
        addr = arg;
        found = volatile_part_range_free(addr, slot_size);
    } else {
        int high = type == 1u || type == 4u;
        for (int i = -1; i < s_nblocks; i++) {
            const Block *b = i >= 0 ? &s_blocks[i] : NULL;
            if (b && (!b->uid || !b->part5)) continue;
            uint64_t candidate;
            if (high) {
                uint64_t end = b ? b->addr : VOLATILE_PART_END;
                if (end < VOLATILE_PART_BASE + slot_size) continue;
                candidate = (end - slot_size) & ~(align - 1u);
            } else {
                uint64_t start = b ? (uint64_t)b->addr + b->slot_size : VOLATILE_PART_BASE;
                candidate = (start + align - 1u) & ~(align - 1u);
            }
            if (!volatile_part_range_free(candidate, slot_size)) continue;
            if (!found || (high ? candidate > addr : candidate < addr)) addr = candidate;
            found = 1;
        }
    }
    if (!found) return HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED;
    if (slot == s_nblocks) s_nblocks++;
    uint32_t uid = sr_alloc_uid();
    s_blocks[slot] = (Block){ uid, (uint32_t)addr, size, (uint32_t)slot_size, 0xFFFFFFFFu, 0u, 0, 1 };
    return uid;
}

/* sceKernelAllocPartitionMemory(partition, name, type, size, addr): the 5th
 * argument arrives in t0 (r8) under MIPS EABI (see stack_arg), not at sp+16.
 * Type dispatch, measured on a PSP-3000 6.61 in partition 2 by PSP-KERNEL-PARTITION-001
 * (docs/HARDWARE_ORACLE.md, 2026-12-08):
 *   0 Low        -> alloc_block first-fit/bump: bottom-up and packed, a gap below a later block
 *                   reused; the 5th argument is ignored. When neither holds it, the lowest gap
 *                   between High blocks and thread stacks (partition_gap_alloc_low).
 *   1 High       -> alloc_block_high: top-down and packed, the end of the highest free range
 *                   that holds the size rounded up to 256 bytes (two 0x100 blocks 0x100 apart, the
 *                   second below; 0x101 takes 0x200); the 5th argument is ignored.
 *   2 Addr       -> sr_alloc_block_at: reserve exactly [addr, addr+size), fail
 *                   with the 0xFFFFFFFFu sentinel when overlapped/out of range
 *                   (the exact firmware error for this case is UNMEASURED, so
 *                   the existing allocator sentinel is propagated exactly as
 *                   the current OOM path already does).
 *   3 LowAligned -> alloc_block_low_aligned: the lowest free address rounded up to the alignment
 *                   (the 5th argument).
 *   4 HighAligned -> alloc_block_high_aligned: (top - size) rounded down to the alignment.
 *   For 3 and 4 an alignment of 0 or one that is not a power of two (measured: 0, 3, 0x60) is
 *   ILLEGAL_ALIGNMENT_SIZE (0x800200E4), and 0x1000000 is accepted (measured; where the PSP
 *   places that block was not recorded, so the rules above placing it are inferred).
 *   With fragmented free memory (PSP-KERNEL-PARTITION-002 and -003, 2026-12-22): Low and
 *   LowAligned take the first free range in address order that holds the block (aligned), High
 *   and HighAligned the highest; neither picks the best fit, and a range that holds the block only
 *   unaligned is passed over. Inferred, not measured: LowAligned's 256-byte minimum for an
 *   alignment under 0x100.
 * Partitions (pspautotests tests/sysmem/partition.expected at f573fe8c, recorded on a PSP): 2,
 * 5 and 6 allocate; 1, 3 and 4 answer ILLEGAL_PARTITION (0x800200D6) and every other number
 * ILLEGAL_ARGUMENT (0x800200D2), and a type past 4 ILLEGAL_MEMBLOCKTYPE. Partition 5 is the
 * volatile region (volatile_part_alloc), where a NULL name answers 0x80020001 as measured; 2 and 6
 * are the one user partition this runtime models (where a PSP places a partition-6 block is
 * UNMEASURED), which still takes a NULL name as no name although the PSP refuses it there too
 * (partition.expected "NULL name"; existing callers rely on it, #341). */
static uint32_t h_AllocPartitionMemory(CpuState *s) {
    /* a0=partition, a1=name, a2=type, a3=size, t0(r8)=addr. Returns a block UID. */
    char name[64];
    uint32_t partition = A0;
    if (partition == 1u || partition == 3u || partition == 4u) return HLE_KERNEL_ERROR_ILLEGAL_PARTITION;
    if (partition != 2u && partition != VOLATILE_PART_ID && partition != 6u)
        return HLE_KERNEL_ERROR_ILLEGAL_ARGUMENT;
    if (A2 > 4u) return HLE_KERNEL_ERROR_ILLEGAL_MEMBLOCKTYPE;
    if (!A1 && partition == VOLATILE_PART_ID) return HLE_KERNEL_ERROR_ERROR;
    if (A1) {
        if (!memory_block_name(A1, name, sizeof(name)))
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    } else {
        name[0] = '\0';
    }
    uint32_t type = A2;
    uint32_t size = A3;
    if (partition == VOLATILE_PART_ID) return volatile_part_alloc(type, size, stack_arg(s, 0));
    /* Size 0, and a size whose 256-byte slot would wrap, is MEMBLOCK_ALLOC_FAILED: memblock.expected
     * records it for sceKernelAllocMemoryBlock, which uOFW forwards to this call on partition 2,
     * and the volatile partition answers the same. */
    if (size == 0u || size > UINT32_MAX - 0xffu) return HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED;
    const uint32_t arg = stack_arg(s, 0);
    if ((type == 3u || type == 4u) && (arg == 0u || (arg & (arg - 1u)) != 0u))
        return HLE_KERNEL_ERROR_ILLEGAL_ALIGNMENT_SIZE;   /* PSP-KERNEL-PARTITION-001 */
    if (!partition_block_record_free())
        return memory_block_records_full_stop("sceKernelAllocPartitionMemory");
    uint32_t uid = type == 2u ? sr_alloc_block_at(arg, size, name)
                 : type == 1u ? alloc_block_high(size)
                 : type == 3u ? alloc_block_low_aligned(size, arg)
                 : type == 4u ? alloc_block_high_aligned(size, arg)
                 : alloc_block(size);
    if (pool_trace_on())
        fprintf(stderr, "sceKernelAllocPartitionMemory: uid=0x%x addr=0x%08x (heap_bump_now=0x%08x)\n",
                uid, sr_last_alloc_addr, s_heap);
    /* A block that cannot be placed is MEMBLOCK_ALLOC_FAILED: an Addr block at 0x08400000,
     * outside the user partition, measured on a PSP-3000 6.61 by PSP-KERNEL-SEM-001
     * vmem-alloc-free and vmem-alloc-held (2026-10-31), as partition.expected records for
     * placements and sizes the partition cannot hold. */
    return uid == 0xFFFFFFFFu ? HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED : uid;
}
static uint32_t h_GetBlockHeadAddr(CpuState *s) { return block_addr(A0); }
static uint32_t h_FreePartitionMemory(CpuState *s) {
    return free_block(A0);
}

static HleMemoryBlock *memory_block_find(uint32_t uid) {
    if (uid == 0u) return NULL;
    for (int i = 0; i < HLE_MAX_MEMORY_BLOCKS; i++)
        if (s_memory_blocks[i].uid == uid) return &s_memory_blocks[i];
    return NULL;
}

/* sceKernelAllocMemoryBlock(name, type, size, SceKernelMemoryBlockAllocOption *opt): a block of
 * the main user partition. Measured on a PSP by pspautotests tests/sysmem/memblock.expected
 * (2ed7c9c5): type 0 and 1 allocate; -1, 2..5 and every larger type return 0x800200D8; size 0 and
 * 0xFFFFFFFF return 0x800200D9; an option block whose size word is anything but 4 (-1, 0..3, 5,
 * 0x11 and larger) returns 0x800200D2, and 4 allocates; a NULL name returns 0x80020001, while an
 * empty name and one longer than the 31-byte name field allocate. uOFW src/kd/sysmem/memblock.c
 * (MIT) gives the same order: the name and option pointers, then the option size, then the type,
 * then sceKernelAllocPartitionMemory(2, name, type, size, 0), whose type 0 is Low and 1 is High.
 * Type 0 is the partition's Low path; type 1 (High) comes from the top of the arena the thread
 * stacks share (alloc_block_high), in a partition based below the runtime stacks too (#2640): what
 * the recording fixes for type 1, that it allocates and that each further block lies its rounded
 * size below the last (memblock.expected lines 9 and 25-33 at
 * 774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party recording made on a PSP), holds in both
 * layouts. Which code an unmapped name or option pointer returns is not measured; the pointer
 * check returns uOFW's 0x800200D3. */
static uint32_t h_AllocMemoryBlock(CpuState *s) {
    (void)s;
    uint32_t kind = A1;
    uint32_t size = A2;
    char name[64];
    if (A0 && !memory_block_name(A0, name, sizeof(name)))
        return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (A3 && !sr_guest_span_readable(A3, 4u))
        return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (A3 && MEM_R32(A3) != 4u) return HLE_KERNEL_ERROR_ILLEGAL_ARGUMENT;
    if (kind >= 2u) return HLE_KERNEL_ERROR_ILLEGAL_MEMBLOCKTYPE;
    if (!A0) return HLE_KERNEL_ERROR_ERROR;
    if (size == 0u || size > UINT32_MAX - 0xffu)
        return HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED;
    int slot = -1;
    for (int i = 0; i < HLE_MAX_MEMORY_BLOCKS; i++) {
        if (s_memory_blocks[i].uid == 0u) { slot = i; break; }
    }
    if (slot < 0 || !partition_block_record_free())
        return memory_block_records_full_stop("sceKernelAllocMemoryBlock");
    uint32_t backing_uid = kind == 1u ? alloc_block_high(size) : alloc_block(size);
    if (backing_uid == 0xffffffffu) return HLE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED;
    uint32_t uid = sr_alloc_uid();
    s_memory_blocks[slot].uid = uid;
    s_memory_blocks[slot].backing_uid = backing_uid;
    return uid;
}

static uint32_t h_GetMemoryBlockAddr(CpuState *s) {
    (void)s;
    HleMemoryBlock *block = memory_block_find(A0);
    if (!block) return HLE_KERNEL_ERROR_UNKNOWN_UID;
    if (!A1 || !sr_guest_span_writable(A1, 4u))
        return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    uint32_t addr = block_addr(block->backing_uid);
    if (addr == 0u) return HLE_KERNEL_ERROR_UNKNOWN_UID;
    MEM_W32(A1, addr);
    return 0;
}

static uint32_t h_FreeMemoryBlock(CpuState *s) {
    (void)s;
    HleMemoryBlock *block = memory_block_find(A0);
    if (!block) return HLE_KERNEL_ERROR_UNKNOWN_UID;
    uint32_t result = free_block(block->backing_uid);
    if (result == 0u) {
        block->uid = 0u;
        block->backing_uid = 0u;
    }
    return result;
}

/* The free bytes above the bump pointer. A block takes whole 256-byte slots, so the count starts at
 * the next slot after the last block, whatever size that block asked for. */
static uint32_t partition_top_free(void) {
    user_partition_init();
    const uint32_t top = user_partition_top();
    const uint32_t start = (s_heap + 0xffu) & ~0xffu;
    return start < top ? top - start : 0u;
}
static uint32_t h_TotalMemSize(CpuState *s) {
    (void)s;
    return user_partition_size();
}
/* sceKernelTotalFreeMemSize: every free byte of the partition. A block costs its size rounded up
 * to 256 bytes and nothing more, and freeing it gives all of that back. pspautotests
 * tests/sysmem/freesize.expected at 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP):
 * eight 0x8000-byte Low blocks lower the total by exactly 0x40000, freeing one of them raises it by
 * 0x8000, and freeing the rest restores the first value; tests/threads/tls/create.expected there: a
 * pool of four 1-byte blocks takes 256 bytes. PSP-SAFE-SCALAR-001 and PSP-KERNEL-PARTITION-001
 * (docs/HARDWARE_ORACLE.md) agree: two 0x100 blocks cost 0x200, and the sizes end where they began. */
static uint32_t h_TotalFreeMemSize(CpuState *s) {
    (void)s;
    uint32_t f = partition_top_free();
    for (int i = 0; i < s_nfree_blocks; i++) f += s_free_blocks[i].size;
    /* The gaps between live High blocks and thread stacks too. PSP-MODULE-START-001
     * (docs/HARDWARE_ORACLE.md): freeing a 0x40000-byte stack above a live one raises the total by
     * exactly that. */
    uint32_t largest_gap;
    return f + partition_gap_bytes(&largest_gap);
}
/* sceKernelMaxFreeMemSize: the largest contiguous free range, above the bump pointer, in the free
 * list, or in a gap above the lowest live High block or thread stack. A Low block of exactly this
 * size allocates and one 0x100 larger does not (freesize.expected, "Allocate near limits"). */
static uint32_t h_MaxFreeMemSize(CpuState *s) {
    (void)s;
    uint32_t max_free = partition_top_free();
    for (int i = 0; i < s_nfree_blocks; i++) {
        /* Beside a fixed block a free block can start or end inside a 256-byte slot. */
        const uint32_t start = (s_free_blocks[i].addr + 0xffu) & ~0xffu;
        const uint32_t end = (s_free_blocks[i].addr + s_free_blocks[i].size) & ~0xffu;
        if (end > start && end - start > max_free) max_free = end - start;
    }
    uint32_t gap;
    (void)partition_gap_bytes(&gap);
    if (gap > max_free) max_free = gap;
    /* A block takes whole 256-byte slots (memblock.expected, recorded on a PSP, quoted in hle.c
     * above partition_high_modelled), so bytes past the last whole slot are free to no request (#5927). */
    return max_free & ~0xffu;
}
/* PSP-measured 2026-10-15 (PSP-3000, firmware 6.61, probe on e45e667b; docs/HARDWARE_ORACLE.md
 * 2026-10-15 entry, PR #1003): an unknown or deleted FPL id returns SCE_KERNEL_ERROR_UNKNOWN_FPLID,
 * and a refer after delete returns it and writes nothing. */
/* PSP-measured 2026-11-10 (PSP-3000, PSP-HLE-KERNEL-STATUS-002, case hle-kernel-pool-bounds;
 * docs/HARDWARE_ORACLE.md): partition 2, attribute 0, one block, NULL options. A block size of 0
 * is refused with SCE_KERNEL_ERROR_ILLEGAL_MEMSIZE, and a 0x7FFFFFFF-byte block the partition
 * cannot hold with SCE_KERNEL_ERROR_NO_MEMORY; neither makes a pool. */
#define FPL_ILLEGAL_MEMSIZE 0x800201b7u
#define FPL_NO_MEMORY 0x80020190u
/* UNMEASURED: a blocking allocate outside a thread keeps the code it returned before the
 * 2026-10-15 measurement; that path was not probed. Block size 0 was measured with one block:
 * with a block count of 0 as well, the code order decides. */
#define FPL_UNMEASURED_NO_SPACE 0x800200d9u

/* The attribute bit that queues a pool's waiters by priority (PSP_FPL_ATTR_PRIORITY and
 * PSP_VPL_ATTR_PRIORITY in the public PSPSDK headers). */
#define POOL_ATTR_PRIORITY 0x100u

/* Which queued waiter a freed block goes to: the first (FIFO), or under the priority attribute
 * the one with the best current priority, the first of equals. pspautotests
 * tests/threads/fpl/priority.expected (70e72391e95b4b5bf6cd7ffd7e0259f52abf9a99, recorded on a
 * PSP): waiters of priority 0x30, 0x34 and 0x31 queued in that order get the block in that order
 * without the attribute, and as 0x30, 0x31, 0x34 with it. */
static int pool_pick_waiter(const uint32_t *thread_uids, int n, uint32_t attr) {
    if (n <= 0) return -1;
    if (!(attr & POOL_ATTR_PRIORITY)) return 0;
    int best = 0;
    uint32_t best_priority = UINT32_MAX;
    for (int i = 0; i < n; i++) {
        SrThreadRunStatus status;
        if (sched_thread_run_status(thread_uids[i], &status) != 0) continue;
        if (status.currentPriority < best_priority) {
            best = i;
            best_priority = status.currentPriority;
        }
    }
    return best;
}

/* A woken waiter that loses the freed block (or wakes for another reason, e.g. a
 * callback) must stay queued, at the head so FIFO order holds; FreeFpl dequeues
 * before it wakes, so without this the thread would block with no one left to
 * wake it. Idempotent: never adds a second entry. */
static void fpl_requeue_waiter_head(FplPool *p, uint32_t thread_uid) {
    for (int i = 0; i < p->nwaiters; i++)
        if (p->waiters[i].thread_uid == thread_uid) return;
    if (p->nwaiters >= FPL_MAX_WAITERS) return;
    for (int j = p->nwaiters; j > 0; j--) p->waiters[j] = p->waiters[j - 1];
    p->waiters[0].thread_uid = thread_uid;
    p->nwaiters++;
}

void fpl_remove_waiter(FplPool *p, uint32_t thread_uid) {
    for (int i = 0; i < p->nwaiters; i++) {
        if (p->waiters[i].thread_uid == thread_uid) {
            for (int j = i; j + 1 < p->nwaiters; j++) {
                p->waiters[j] = p->waiters[j + 1];
            }
            p->nwaiters--;
            break;
        }
    }
}

static int fpl_waiter_queued(const FplPool *p, uint32_t thread_uid) {
    for (int i = 0; i < p->nwaiters; i++)
        if (p->waiters[i].thread_uid == thread_uid) return 1;
    return 0;
}

/* Appends the thread at the tail; a thread already queued keeps its one entry. 0 when full. */
static int fpl_enqueue_waiter(FplPool *p, uint32_t thread_uid) {
    for (int i = 0; i < p->nwaiters; i++)
        if (p->waiters[i].thread_uid == thread_uid) return 1;
    if (p->nwaiters >= FPL_MAX_WAITERS) return 0;
    p->waiters[p->nwaiters++].thread_uid = thread_uid;
    return 1;
}

/* A wait that ends with a latched result (WAIT_RELEASE, CANCEL, DELETE) leaves the queue: the
 * entry would otherwise keep nwaiters above zero, so every later allocate would queue behind a
 * thread that no longer waits, and a FreeFpl would hand its wake to that thread. */
static uint32_t fpl_wait_ended(uint32_t uid, uint32_t thread_uid, uint32_t result) {
    FplPool *p = fpl_lookup(uid);
    if (p) fpl_remove_waiter(p, thread_uid);
    return result;
}

/* The code for an address that sceKernelFreeFpl and sceKernelFreeVpl refuse: 0x800200D3 for a
 * kernel address and 0x800201B6 for any other that is no block the pool gave out (NULL, a stack
 * address, a block already free, an offset into a block, another pool's block). pspautotests
 * tests/threads/fpl/free.expected and tests/threads/vpl/free.expected at
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP). They record 0x800200D3 for
 * 0xDEADBEEF alone; that bit 31 is what counts is inferred from it. */
#define POOL_NOT_A_BLOCK 0x800201b6u
static uint32_t pool_bad_block(uint32_t addr) {
    return (addr & 0x80000000u) ? SCE_KERNEL_ERROR_KERNEL_ILLEGAL_ADDR : POOL_NOT_A_BLOCK;
}

static int s_fpl_bad_opt_noted;   /* the unreadable-option refusal has been logged this run */

static uint32_t h_CreateFpl(CpuState *s) {
    /* a0=name, a1=partition, a2=attr, a3=blockSize. 5th arg (numBlocks) is in t0 (r8). */
    char name[32] = {0};
    if (A0) (void)guest_cstr(A0, name, sizeof(name));
    uint32_t bsize = A3;
    uint32_t nblocks = stack_arg(s, 0);
    uint32_t opt = stack_arg(s, 1);
    if (!bsize || !nblocks) return FPL_ILLEGAL_MEMSIZE;
    /* The option struct is SceKernelFplOptParam2 {size, alignment}. Every block starts on the
     * alignment, so blocks lie blockSize rounded up to it apart. pspautotests
     * tests/threads/fpl/allocate.expected (recorded on a PSP): with alignment 32 a 0x10-byte
     * pool's second block is 32 bytes after its first; tests/threads/fpl/create.expected: an
     * alignment that is not a power of two (-1, 3, 5, 6, 7, 36, 0x7FFFFFFF) is
     * SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT, and 0, 1, 2 and the powers up to 4096 make a pool.
     * hle-async-pools (#2397, boot 453): minimum stride alignment 4. Option sizes 0 and 4
     * ignore alignment, 7 and above use it. Sizes 5 and 6 are inferred. */
    uint32_t align = 4u;
    if (opt) {
        if (opt & 0x80000000u) return SCE_KERNEL_ERROR_KERNEL_ILLEGAL_ADDR;
        /* An unreadable user option remains unmeasured. */
        if (!sr_guest_span_readable(opt, 4u) ||
            (MEM_R32(opt) > 4u && !sr_guest_span_readable(opt, 8u))) {
            if (!s_fpl_bad_opt_noted) {
                s_fpl_bad_opt_noted = 1;
                fprintf(stderr, "HLE: sceKernelCreateFpl: option pointer 0x%08x is not readable; "
                                "returning SCE_KERNEL_ERROR_ILLEGAL_ADDR (UNMEASURED, project model)\n",
                        opt);
            }
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        }
        if (MEM_R32(opt) > 4u) {
            align = MEM_R32(opt + 4u);
            if ((align & (align - 1u)) != 0u) return SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT;
            if (align < 4u) align = 4u;
        }
    }
    const uint64_t stride64 = ((uint64_t)bsize + align - 1u) & ~(uint64_t)(align - 1u);
    /* The pool spans stride * nblocks bytes, computed without wrapping. A product past 4 GB is
     * a pool no partition holds; it is refused like the measured 0x7FFFFFFF-byte block
     * (UNMEASURED for a product that wraps 32 bits). */
    uint64_t total64 = stride64 * nblocks;
    if (total64 > UINT32_MAX) return FPL_NO_MEMORY;
    uint32_t total = (uint32_t)total64;
    /* A partition block starts on 256 bytes; a stricter alignment takes the slack it may need
     * to move the pool's first block up to it. */
    const uint32_t slack = align > 0x100u ? align - 0x100u : 0u;
    if (total > UINT32_MAX - slack) return FPL_NO_MEMORY;
    uint32_t block_uid = alloc_block(total + slack);
    if (block_uid == 0xFFFFFFFFu) return FPL_NO_MEMORY;
    uint32_t pool = (block_addr(block_uid) + align - 1u) & ~(align - 1u);
    uint32_t *free_blocks = (uint32_t *)calloc(nblocks, sizeof(uint32_t));
    uint8_t *allocated = (uint8_t *)calloc(nblocks, sizeof(uint8_t));
    if (!free_blocks || !allocated) {
        free(free_blocks);
        free(allocated);
        free_block(block_uid);
        return FPL_NO_MEMORY;
    }
    FplPool *p = fpl_new_slot();
    if (p->free_blocks) free(p->free_blocks);
    if (p->allocated) free(p->allocated);
    memset(p, 0, sizeof *p);
    /* The UID comes from the shared pool, so it never aliases another kernel object. */
    uint32_t uid = sr_alloc_uid();
    p->uid = uid;
    p->base = pool;
    p->cur = pool;
    p->end = pool + total;
    p->bsize = bsize;
    p->stride = (uint32_t)stride64;
    p->used = 1;
    p->block_uid = block_uid;
    p->attr = A2;
    memcpy(p->name, name, sizeof(p->name));
    p->nblocks = (int)nblocks;
    p->free_blocks = free_blocks;
    p->allocated = allocated;
    if (pool_trace_on())
        fprintf(stderr, "sceKernelCreateFpl: uid=0x%x pool_uid=0x%x base=0x%08x bsize=%u nblocks=%u total=%u\n",
                uid, block_uid, pool, bsize, nblocks, total);
    return uid;
}

/* The blocks are given out in turn: first each one from the bottom up, then the freed ones, the
 * longest free first. pspautotests tests/threads/fpl/tryallocate.expected and allocate.expected,
 * "Allocation order" (recorded on a PSP): with block 2 of 8 held and block 1 freed, the next
 * allocation is block 3, and with that freed, block 4. hle-async-pools confirms FIFO reuse
 * after freeing blocks 2, 0, 3, 1. */
static uint32_t fpl_try_allocate_internal(FplPool *p, uint32_t *addr_out) {
    if (p->end - p->cur >= p->stride) {
        uint32_t addr = p->cur;
        p->cur += p->stride;
        uint32_t bidx = (addr - p->base) / p->stride;
        if (p->allocated && bidx < (uint32_t)p->nblocks) p->allocated[bidx] = 1;
        *addr_out = addr;
        return 0;
    }
    if (p->nfree > 0) {
        uint32_t addr = p->free_blocks[p->free_head];
        p->free_head = (p->free_head + 1) % p->nblocks;
        p->nfree--;
        uint32_t bidx = (addr - p->base) / p->stride;
        if (p->allocated && bidx < (uint32_t)p->nblocks) p->allocated[bidx] = 1;
        *addr_out = addr;
        return 0;
    }
    return HLE_KERNEL_ERROR_NO_MEMORY; /* PSP-measured 2026-10-15: exhausted TryAllocateFpl */
}

static uint32_t h_TryAllocateFpl(CpuState *s) {
    /* a0=fplUid, a1=dataPtrOut. Returns 0 on success. */
    uint32_t uid = A0, out = A1;
    FplPool *p = fpl_lookup(uid);
    if (!p) {
        if (pool_trace_on()) fprintf(stderr, "sceKernelTryAllocateFpl: bad uid=0x%x\n", uid);
        return SCE_KERNEL_ERROR_UNKNOWN_FPLID;
    }
    if (out && !sr_guest_span_writable(out, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    uint32_t addr = 0;
    uint32_t err = fpl_try_allocate_internal(p, &addr);
    if (err) {
        if (pool_trace_on()) fprintf(stderr, "sceKernelTryAllocateFpl: pool 0x%x exhausted\n", uid);
        return err;
    }
    if (out) MEM_W32(out, addr);
    if (pool_trace_on())
        fprintf(stderr, "sceKernelTryAllocateFpl: uid=0x%x -> 0x%08x (cur=0x%08x)\n", uid, addr, p->cur);
    return 0;
}

/* The wait of sceKernelAllocateFpl[CB] once the thread is queued. `restored`: a direct save state put
 * the thread back inside the block, which has just ended. */
static uint32_t fpl_wait(CpuState *s, uint64_t end_time, int is_cb, int restored) {
    const uint32_t uid = A0, out = A1, toptr = A2;
    const uint32_t cur_thid = sched_current_uid();
    FplPool *p = fpl_lookup(uid);
    uint32_t addr = 0;
    for (;;) {
        int timed_out = 0;
        if (restored) {
            uint64_t words[SR_PARK_WORDS];
            timed_out = sched_finish_parked_block(toptr != 0u, words);
            end_time = words[0];
            restored = 0;
        } else {
            if (is_cb && sr_thread_has_pending_callbacks(cur_thid)) {
                sr_thread_dispatch_callbacks();
                p = fpl_lookup(uid);
                if (!p) return SCE_KERNEL_ERROR_WAIT_DELETE;
                sched_vtime_refresh();
                /* A FreeFpl made while the callbacks ran picked this thread and dequeued it, but its
                 * wake found the thread running, not parked: take the freed block now, or go back to
                 * the head of the queue, rather than park with no entry for any FreeFpl to wake. */
                if (!fpl_waiter_queued(p, cur_thid)) {
                    if (fpl_try_allocate_internal(p, &addr) == 0) {
                        if (out) MEM_W32(out, addr);
                        if (toptr) {
                            uint64_t now = sched_vtime_us();
                            MEM_W32(toptr, now < end_time ? (uint32_t)(end_time - now) : 0u);
                        }
                        return 0;
                    }
                    fpl_requeue_waiter_head(p, cur_thid);
                }
                continue;
            }

            /* PSP-B3-01: FPL waits report waitType 7 */
            sched_set_current_wait_kind(7);

            uint32_t remaining = 0u;
            if (toptr) {
                sched_vtime_refresh();
                uint64_t now = sched_vtime_us();
                if (now >= end_time) {
                    p = fpl_lookup(uid);
                    if (p) fpl_remove_waiter(p, cur_thid);
                    MEM_W32(toptr, 0u);
                    return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
                }
                remaining = (uint32_t)(end_time - now);
            }
            if (is_cb) sched_set_current_cb_wait(1);
            sched_park_next_block(SR_PARK_FPL, end_time, 0u);
            if (toptr) timed_out = sched_block_on_timeout(uid, remaining);
            else sched_block_on(uid);
        }
        if (is_cb) sched_set_current_cb_wait(0);

        uint32_t woken = 0;
        if (sched_take_wake_result(&woken)) {
            /* PSPAutotests tests/threads/fpl/{cancel,delete}.expected (rev 49ed32cd, recorded on a
             * PSP): a 10000 us wait ended by either call holds 8 ms, so the time left is written. */
            if (toptr && (woken == SCE_KERNEL_ERROR_WAIT_CANCEL || woken == SCE_KERNEL_ERROR_WAIT_DELETE)) {
                sched_vtime_refresh();
                uint64_t now = sched_vtime_us();
                MEM_W32(toptr, now < end_time ? (uint32_t)(end_time - now) : 0u);
            }
            return fpl_wait_ended(uid, cur_thid, woken);
        }

        p = fpl_lookup(uid);
        if (!p) return SCE_KERNEL_ERROR_WAIT_DELETE;

        if (fpl_try_allocate_internal(p, &addr) == 0) {
            if (out) MEM_W32(out, addr);
            if (toptr) {
                sched_vtime_refresh();
                uint64_t now = sched_vtime_us();
                MEM_W32(toptr, now < end_time ? (uint32_t)(end_time - now) : 0u);
            }
            return 0;
        }

        if (timed_out) {
            fpl_remove_waiter(p, cur_thid);
            MEM_W32(toptr, 0u);
            return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
        }
        fpl_requeue_waiter_head(p, cur_thid);
    }
}
uint32_t hle_fpl_wait_restored(CpuState *s, int is_cb) { return fpl_wait(s, 0u, is_cb, 1); }

/* sceKernelAllocateFpl / ...CB are the BLOCKING allocate forms, so unlike
 * sceKernelTryAllocateFpl they are subject to the interrupt/dispatch context rule.
 * waits.expected puts the context decision ahead of the FPL object lookup: a bad
 * fpl id answers CAN_NOT_WAIT rather than the bad-id error, and so does a valid
 * pool that could have satisfied the request immediately; in an interrupt handler
 * both answer ILLEGAL_CONTEXT (L347-L350). One leading check covers all of them
 * before any lookup or mutation. */
static uint32_t allocate_fpl_common(CpuState *s, int is_cb) {
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;

    uint32_t uid = A0, out = A1, toptr = A2;
    FplPool *p = fpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_FPLID;

    if (out && !sr_guest_span_writable(out, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    uint64_t end_time = 0;
    if (toptr) {
        if (!sr_guest_span_writable(toptr, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        uint32_t usec = MEM_R32(toptr);
        if (usec == 0) {
            uint32_t addr = 0;
            if (p->nwaiters == 0 && fpl_try_allocate_internal(p, &addr) == 0) {
                if (out) MEM_W32(out, addr);
                return 0;
            }
            return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
        }
        sched_vtime_refresh();
        end_time = sched_vtime_deadline_after((uint64_t)usec);
    }

    uint32_t addr = 0;
    if (p->nwaiters == 0 && fpl_try_allocate_internal(p, &addr) == 0) {
        if (out) MEM_W32(out, addr);
        return 0;
    }

    uint32_t cur_thid = sched_current_uid();
    if (cur_thid == 0) {
        /* Direct invocation outside scheduler thread fiber cannot block */
        return FPL_UNMEASURED_NO_SPACE;
    }

    if (!fpl_enqueue_waiter(p, cur_thid)) return 0x80020190u; /* SCE_KERNEL_ERROR_NO_MEMORY */

    return fpl_wait(s, end_time, is_cb, 0);
}

static uint32_t h_AllocateFpl(CpuState *s) {
    return allocate_fpl_common(s, 0);
}

static uint32_t h_AllocateFplCB(CpuState *s) {
    return allocate_fpl_common(s, 1);
}

/* pspautotests tests/threads/fpl/delete.expected (70e72391, recorded on a PSP): a NULL, invalid
 * or already deleted id is UNKNOWN_FPLID (0x8002019D), and every waiter returns WAIT_DELETE.
 * The pool is gone before a waiter wakes: a stronger waiter runs at once, and one that calls the
 * pool again must find it unknown rather than queue on a pool about to be freed. */
static uint32_t h_DeleteFpl(CpuState *s) {
    uint32_t uid = A0;
    FplPool *p = fpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_FPLID;
    uint32_t block_uid = p->block_uid;
    if (p->free_blocks) free(p->free_blocks);
    if (p->allocated) free(p->allocated);
    memset(p, 0, sizeof *p);
    if (block_uid) {
        free_block(block_uid);
    }
    if (sched_count_waiters(uid)) {
        sched_wake_with_result(uid, SCE_KERNEL_ERROR_WAIT_DELETE);
        return sched_preempt_answer(0u);
    }
    return 0;
}

/* sceKernelCancelFpl(fplid, int *numWaitThreads). PSPAutotests tests/threads/fpl/cancel.expected (rev
 * 49ed32cd, recorded on a PSP): 0, the number of waiting threads stored when the pointer is not NULL,
 * every waiter returned WAIT_CANCEL and the blocks left as they were, free or handed out; a NULL,
 * invalid or deleted id is UNKNOWN_FPLID with the count untouched. An unmapped count pointer is not
 * measured and stops the run by name.
 * The queue drops the waiters here, not when each one runs: a FreeFpl in between must not pick a
 * thread that no longer waits. */
static uint32_t h_CancelFpl(CpuState *s) {
    const uint32_t uid = A0, nump = A1;
    FplPool *p = fpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_FPLID;
    if (nump && !sr_guest_span_writable(nump, 4u))
        return hle_unmodelled_stop("sceKernelCancelFpl", "with an unwritable count 0x%08x is not measured", nump);
    uint32_t cancelled = 0u;
    for (int i = 0; i < p->nwaiters;) {
        const uint32_t thread = p->waiters[i].thread_uid;
        if (sched_wake_waiter_of_object_with_result(uid, thread, SCE_KERNEL_ERROR_WAIT_CANCEL)) {
            fpl_remove_waiter(p, thread);
            cancelled++;
        } else {
            i++;   /* in a callback, not parked on the pool: it keeps its place (not measured) */
        }
    }
    if (nump) MEM_W32(nump, cancelled);
    if (cancelled) sched_preempt();
    return 0;
}

static uint32_t h_FreeFpl(CpuState *s) {
    if (sched_servicing_interrupts()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    uint32_t uid = A0, addr = A1;
    FplPool *p = fpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_FPLID;
    /* UNMEASURED: whether a kernel address is refused before an unknown pool, as FreeVpl does.
     * Offsets, so no sum wraps: the block [addr, addr + stride) lies wholly inside the pool. */
    uint32_t span = p->end - p->base;
    uint32_t off = addr - p->base;
    if (addr < p->base || off >= span || span - off < p->stride || (off % p->stride) != 0) {
        return pool_bad_block(addr);
    }
    uint32_t bidx = off / p->stride;
    if (p->allocated && bidx < (uint32_t)p->nblocks && !p->allocated[bidx]) {
        return pool_bad_block(addr);   /* already free */
    }
    if (p->allocated && bidx < (uint32_t)p->nblocks) p->allocated[bidx] = 0;
    if (p->free_blocks && p->nfree < p->nblocks) {
        p->free_blocks[(int)(((int64_t)p->free_head + p->nfree) % p->nblocks)] = addr;
        p->nfree++;
    }
    /* Wake one waiter, chosen by the pool's queue order (pool_pick_waiter). */
    if (p->nwaiters > 0) {
        uint32_t uids[FPL_MAX_WAITERS];
        for (int j = 0; j < p->nwaiters; j++) uids[j] = p->waiters[j].thread_uid;
        const int pick = pool_pick_waiter(uids, p->nwaiters, p->attr);
        uint32_t next_thread = p->waiters[pick].thread_uid;
        for (int j = pick; j + 1 < p->nwaiters; j++) {
            p->waiters[j] = p->waiters[j + 1];
        }
        p->nwaiters--;
        sched_wake_one_object_waiter(uid, next_thread);
        return sched_preempt_answer(0u);
    }
    return 0;
}

/* sceKernelReferFplStatus(fplid, SceKernelFplInfo *info). The 56-byte struct follows the public
 * PSPSDK SceKernelFplInfo field order: size(0), name[32](4), attr(36), blockSize(40),
 * numBlocks(44), freeBlocks(48), numWaitThreads(52). The write rule is the one measured for the
 * sema, event-flag and mailbox status calls (PSP-KERNEL-STATUS-001): a caller size of 0 writes
 * nothing and succeeds; otherwise min(size, 56) bytes of a struct whose size word is 56 reach
 * guest memory. The 56-byte size word was measured on the PSP-3000 oracle (2026-10-10,
 * hle-kernel-status: sceKernelReferFplStatus reports 0x38).
 * freeBlocks is the free-list length plus the blocks not yet handed out from the bump region. */
typedef struct {
    uint32_t size;
    char     name[32];
    uint32_t attr;
    int32_t  blockSize;
    int32_t  numBlocks;
    int32_t  freeBlocks;
    int32_t  numWaitThreads;
} SceKernelFplInfo;

static uint32_t h_ReferFplStatus(CpuState *s) {
    uint32_t uid = A0;
    uint32_t info_addr = A1;
    if (!info_addr || !sr_guest_span_readable(info_addr, 4u))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    FplPool *p = fpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_FPLID;
    uint32_t input_size = MEM_R32(info_addr);
    if (input_size == 0) return 0;
    uint32_t write_len = input_size < (uint32_t)sizeof(SceKernelFplInfo)
                         ? input_size : (uint32_t)sizeof(SceKernelFplInfo);
    if (!sr_guest_span_writable(info_addr, write_len))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    SceKernelFplInfo info;
    memset(&info, 0, sizeof(info));
    info.size = (uint32_t)sizeof(SceKernelFplInfo);
    memcpy(info.name, p->name, sizeof(info.name));
    info.attr = p->attr;
    info.blockSize = (int32_t)p->bsize;
    info.numBlocks = p->nblocks;
    info.freeBlocks = p->nfree + (int32_t)((p->end - p->cur) / p->stride);
    info.numWaitThreads = p->nwaiters;
    for (uint32_t i = 0; i < write_len; i++)
        MEM_W8(info_addr + i, ((const uint8_t *)&info)[i]);
    return 0;
}
/* PSP-measured (docs/HARDWARE_ORACLE.md kernel-object semantics, PSP-B1-01, "FPL and VPL"): a
 * 1024-byte VPL reports 992 bytes, each allocation costs roundup(size, 8) + 8, and allocations
 * run from high addresses downward. PSP-HLE-KERNEL-STATUS-002 (2026-11-10, PSP-3000) agrees: a
 * 0x1000-byte VPL takes 15 allocations of 0x100 and refuses the 16th with NO_MEMORY, and
 * pspautotests tests/threads/vpl/refer.expected reports poolSize 0xFFE0 for a 0x10000 pool.
 * hle-async-pools (#2397, boot 453): round up to 8, reserve the first 0x18 and last 8
 * bytes, and put each block's 8-byte header just below its address. */
#define VPL_POOL_HEADER 0x20u
#define VPL_BLOCK_HEADER 8u
#define VPL_GRANULE 8u
/* PSP-measured (docs/HARDWARE_ORACLE.md kernel-object error table, PSP-B1-01): an unknown VPL id
 * returns SCE_KERNEL_ERROR_UNKNOWN_VPLID. */
/* UNMEASURED: a blocking allocate outside a thread. */
#define VPL_EXHAUSTED 0x800200d9u
/* pspautotests tests/threads/vpl/try.expected ("More than remaining", "All remaining", "1 byte
 * (none left)"): a request that no free block can hold answers SCE_KERNEL_ERROR_NO_MEMORY, as the
 * 16th allocation of PSP-HLE-KERNEL-STATUS-002 did on the PSP-3000. */
#define VPL_NO_SPACE 0x80020190u
/* pspautotests tests/threads/vpl/allocate.expected and try.expected: a request of 0 bytes, of
 * -1 bytes, or larger than the pool answers 0x800201B7 from Allocate, AllocateCB (with and
 * without timeout) and TryAllocate. */
#define VPL_ILLEGAL_SIZE 0x800201b7u

/* Grow a pool array to hold `need` entries. A host that cannot provide them stops the run
 * by name: refusing the guest would report a full pool that is not full. */
static void *vpl_reserve(void *items, int *cap, int need, size_t item_size) {
    if (need <= *cap) return items;
    int grown = *cap ? *cap : 16;
    while (grown < need) grown *= 2;
    void *next = realloc(items, (size_t)grown * item_size);
    if (!next) {
        fprintf(stderr, "VPL: host allocation of %d entries failed\n", grown);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, 0u, (uint32_t)grown, (uint32_t)item_size);
        abort();
    }
    *cap = grown;
    return next;
}

void vpl_release(VplPool *p) {
    free(p->free);
    free(p->allocs);
    memset(p, 0, sizeof *p);
}

static void vpl_insert_free(VplPool *p, uint32_t addr, uint32_t size) {
    int i = 0;
    while (i < p->nfree && p->free[i].addr < addr) i++;
    p->free = vpl_reserve(p->free, &p->free_cap, p->nfree + 1, sizeof *p->free);
    memmove(&p->free[i + 1], &p->free[i], (size_t)(p->nfree - i) * sizeof *p->free);
    p->free[i] = (VplSpan){addr, size};
    p->nfree++;
    p->next_free = i;
    /* Coalesce all touching neighbors. */
    for (i = 0; i + 1 < p->nfree;) {
        if (p->free[i].addr + p->free[i].size == p->free[i + 1].addr) {
            p->free[i].size += p->free[i + 1].size;
            if (p->next_free == i + 1) p->next_free = i;
            for (int j = i + 1; j + 1 < p->nfree; ++j) p->free[j] = p->free[j + 1];
            --p->nfree;
        } else ++i;
    }
}

static void vpl_erase_waiter(VplPool *p, int index) {
    p->nwaiters--;
    memmove(&p->waiters[index], &p->waiters[index + 1],
            (size_t)(p->nwaiters - index) * sizeof *p->waiters);
}

static int vpl_reservation_index(const VplPool *p, SrWaitHandle invocation) {
    for (int i = 0; i < p->nallocs; ++i)
        if (p->allocs[i].reservation == invocation) return i;
    return -1;
}

static void vpl_free_allocation(VplPool *p, int index) {
    VplAlloc block = p->allocs[index];
    p->allocs[index] = p->allocs[--p->nallocs];
    vpl_insert_free(p, block.addr - VPL_BLOCK_HEADER, block.size);
}

/* The bytes a pool hands out, which ReferVplStatus reports as poolSize. */
static uint32_t vpl_pool_size(const VplPool *p) {
    return p->size <= 0x30u ? 0u : p->size - VPL_POOL_HEADER;
}

/* hle-async-pools: the last eight sizes are legal but leave no room for a block header. */
static int vpl_request_illegal(const VplPool *p, uint32_t request) {
    return request == 0 || request > vpl_pool_size(p);
}

/* pspautotests tests/threads/vpl/create.expected (70e72391, recorded on a PSP): a pool the
 * partition cannot hold (0x10000000 bytes) is SCE_KERNEL_ERROR_NO_MEMORY (0x80020190). */
static uint32_t h_CreateVpl(CpuState *s) {
    uint32_t size = A3;
    if (size == 0) return VPL_ILLEGAL_SIZE;
    if (size > UINT32_MAX - (VPL_GRANULE - 1u)) return VPL_NO_SPACE;
    size = (size + VPL_GRANULE - 1u) & ~(VPL_GRANULE - 1u);
    uint32_t block_uid = alloc_block(size);
    if (block_uid == 0xFFFFFFFFu) return VPL_NO_SPACE;
    uint32_t base = block_addr(block_uid);
    VplPool *p = vpl_new_slot();
    vpl_release(p);
    p->base = base; p->size = size; p->block_uid = block_uid; p->used = 1;
    p->attr = A2;
    /* The UID comes from the shared pool, so it never aliases another kernel object. */
    p->uid = sr_alloc_uid();
    if (A0) (void)guest_cstr(A0, p->name, (int)sizeof p->name);
    if (vpl_pool_size(p)) vpl_insert_free(p, base + 0x18u, vpl_pool_size(p));
    return p->uid;
}

static uint32_t vpl_try_allocate_internal(VplPool *p, uint32_t request,
                                          SrWaitHandle reservation, uint32_t *addr_out) {
    if (vpl_request_illegal(p, request)) return VPL_ILLEGAL_SIZE;
    /* vpl-holes and vpl-fit: start at the last free or split, then search upward and wrap. */
    uint32_t need = ((request + (VPL_GRANULE - 1u)) & ~(VPL_GRANULE - 1u)) + VPL_BLOCK_HEADER;
    for (int n = 0; n < p->nfree; ++n) {
        int i = (p->next_free + n) % p->nfree;
        if (p->free[i].size >= need) {
            p->free[i].size -= need;
            uint32_t addr = p->free[i].addr + p->free[i].size + VPL_BLOCK_HEADER;
            if (!p->free[i].size) {
                for (int j = i; j + 1 < p->nfree; ++j) p->free[j] = p->free[j + 1];
                --p->nfree;
            }
            p->next_free = i < p->nfree ? i : 0;
            p->allocs = vpl_reserve(p->allocs, &p->allocs_cap, p->nallocs + 1, sizeof *p->allocs);
            p->allocs[p->nallocs++] = (VplAlloc){addr, need, reservation};
            *addr_out = addr;
            return 0;
        }
    }
    return VPL_NO_SPACE;
}

/* Current FIFO/priority policy among eligible invocations. An outer CB wait
 * cannot use a VPL wake while its callback is waiting on another object.
 * Its own allocation reenters this selection after the callback returns.
 * This exclusion is code-derived, separately from the measured non-CB order. */
static int vpl_pick_eligible_waiter(const VplPool *p, SrWaitHandle executing) {
    uint32_t uids[VPL_MAX_WAITERS];
    int indices[VPL_MAX_WAITERS];
    int count = 0;
    for (int i = 0; i < p->nwaiters; ++i) {
        SrWaitHandle invocation = p->waiters[i].invocation;
        SrWaitState state;
        uint32_t owner;
        if (sched_wait_state(invocation, &state, &owner) &&
            (state == SR_WAIT_BLOCKED ||
             (invocation == executing && state == SR_WAIT_EXECUTING))) {
            uids[count] = owner;
            indices[count++] = i;
        }
    }
    return count ? indices[pool_pick_waiter(uids, count, p->attr)] : -1;
}

/* PSPAutotests e37443a681c6 tests/threads/vpl/priority.expected, PRIORITY / half:
 * the first recipient observes both fitting blocks already charged, with five
 * of the seven requests still queued. Charge every fitting grant before the
 * release can preempt into a recipient. */
static int vpl_grant_waiters(VplPool *p, SrWaitHandle executing) {
    int granted = 0;
    for (int pick; (pick = vpl_pick_eligible_waiter(p, executing)) >= 0;) {
        VplWaiter waiter = p->waiters[pick];
        uint32_t addr;
        if (vpl_try_allocate_internal(p, waiter.size, waiter.invocation, &addr) != 0u) break;
        vpl_erase_waiter(p, pick);
        if (sched_wait_complete(waiter.invocation, 0u)) {
            granted |= waiter.invocation != executing;
        } else {
            /* No guest dispatch happened since the append. */
            vpl_free_allocation(p, p->nallocs - 1);
        }
    }
    return granted;
}

/* The wait can leave the queue without receiving a block. If it already owns
 * a reservation but its syscall never consumes it, return that block too.
 * Detach can run during thread teardown, so only its caller may preempt. */
int hle_vpl_detach(SrWaitHandle invocation, uint32_t uid) {
    VplPool *p = vpl_lookup(uid);
    if (!p) return 0;
    for (int i = 0; i < p->nwaiters; ++i) {
        if (p->waiters[i].invocation == invocation) {
            vpl_erase_waiter(p, i);
            /* A non-fitting head can block smaller requests even in a free pool. */
            return vpl_grant_waiters(p, 0u);
        }
    }
    int index = vpl_reservation_index(p, invocation);
    if (index < 0) return 0;
    vpl_free_allocation(p, index);
    return vpl_grant_waiters(p, 0u);
}

static uint32_t h_TryAllocateVpl(CpuState *s) {
    VplPool *p = vpl_lookup(A0);
    uint32_t request = A1, out = A2;
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    if (vpl_request_illegal(p, request)) return VPL_ILLEGAL_SIZE;
    if (out && !sr_guest_span_writable(out, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    uint32_t addr = 0;
    uint32_t err = vpl_try_allocate_internal(p, request, 0u, &addr);
    if (err) return err;
    if (out) MEM_W32(out, addr);
    return 0;
}

/* The wait of sceKernelAllocateVpl[CB] once its record stands. `restored`: a direct save state put the
 * thread back inside the block, which has just ended, or before it, where others had been given memory. */
static uint32_t vpl_wait(CpuState *s, SrWaitHandle invocation, uint64_t end_time, int is_cb, int restored) {
    const uint32_t uid = A0, out = A2, toptr = A3;
    const uint32_t cur_thid = sched_current_uid();
    VplPool *p;
    uint32_t result;
    int timed_out = 0;
    if (restored) {
        uint64_t words[SR_PARK_WORDS];
        if (sched_parked_wait() == SR_PARK_VPL_GRANTED) {
            (void)sched_finish_parked_block(0, words);
            invocation = words[1];
        } else {
            timed_out = sched_finish_parked_wait_block(toptr != 0u, words, &invocation);
        }
        end_time = words[0];
    }
    for (;;) {
        if (sched_wait_take_result(invocation, &result)) break;
        if (timed_out) {
            result = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
            break;
        }
        if (is_cb && sr_thread_has_pending_callbacks(cur_thid)) {
            sched_wait_callback(invocation, 1);
            sr_thread_dispatch_callbacks();
            sched_wait_callback(invocation, 0);
            p = vpl_lookup(uid);
            sched_vtime_refresh();
            if (p && (!toptr || sched_vtime_us() < end_time) &&
                vpl_grant_waiters(p, invocation)) sched_preempt_parked(SR_PARK_VPL_GRANTED, end_time, invocation);
            continue;
        }

        uint32_t remaining = 0u;
        if (toptr) {
            sched_vtime_refresh();
            uint64_t now = sched_vtime_us();
            if (now >= end_time) {
                result = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
                break;
            }
            remaining = (uint32_t)(end_time - now);
        }
        sched_set_current_wait_kind(6); /* PSP waitType 6 = VPL. */
        sched_park_next_block(SR_PARK_VPL, end_time, 0u);
        timed_out = sched_wait_block(invocation, remaining, toptr != 0u);
    }

    if (result == 0u) {
        p = vpl_lookup(uid);
        int index = p ? vpl_reservation_index(p, invocation) : -1;
        if (index < 0) {
            result = SCE_KERNEL_ERROR_WAIT_DELETE;
        } else if ((out && !sr_guest_span_writable(out, 4u)) ||
                   (toptr && !sr_guest_span_writable(toptr, 4u))) {
            result = SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        } else {
            const uint32_t addr = p->allocs[index].addr;
            p->allocs[index].reservation = 0u;
            if (out) MEM_W32(out, addr);
            if (toptr) {
                sched_vtime_refresh();
                uint64_t now = sched_vtime_us();
                MEM_W32(toptr, now < end_time ? (uint32_t)(end_time - now) : 0u);
            }
        }
    } else if (result == SCE_KERNEL_ERROR_WAIT_TIMEOUT && toptr) {
        if (sr_guest_span_writable(toptr, 4u)) MEM_W32(toptr, 0u);
        else result = SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return sched_wait_finish(invocation) ? sched_preempt_answer(result) : result;
}
uint32_t hle_vpl_wait_restored(CpuState *s, int is_cb) { return vpl_wait(s, 0u, 0u, is_cb, 1); }

static uint32_t allocate_vpl_common(CpuState *s, int is_cb) {
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;

    uint32_t uid = A0, request = A1, out = A2, toptr = A3;
    VplPool *p = vpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    if (vpl_request_illegal(p, request)) return VPL_ILLEGAL_SIZE;
    if (out && !sr_guest_span_writable(out, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    uint64_t end_time = 0;
    if (toptr) {
        if (!sr_guest_span_writable(toptr, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        uint32_t usec = MEM_R32(toptr);
        if (usec == 0) {
            uint32_t addr = 0;
            if (p->nwaiters == 0 && vpl_try_allocate_internal(p, request, 0u, &addr) == 0) {
                if (out) MEM_W32(out, addr);
                return 0;
            }
            return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
        }
        sched_vtime_refresh();
        end_time = sched_vtime_deadline_after((uint64_t)usec);
    }

    uint32_t addr = 0;
    if (p->nwaiters == 0 && vpl_try_allocate_internal(p, request, 0u, &addr) == 0) {
        if (out) MEM_W32(out, addr);
        return 0;
    }

    uint32_t cur_thid = sched_current_uid();
    if (cur_thid == 0) return VPL_EXHAUSTED;
    if (p->nwaiters >= VPL_MAX_WAITERS) return HLE_KERNEL_ERROR_NO_MEMORY;
    SrWaitHandle invocation = sched_wait_begin(uid, end_time, is_cb, hle_vpl_detach);
    if (!invocation) return HLE_KERNEL_ERROR_NO_MEMORY;
    p->waiters[p->nwaiters++] = (VplWaiter){invocation, request};
    /* A stronger arrival can already be eligible with free bytes beside a
     * non-fitting lower-priority wait (PSPAutotests PRIORITY / whole).
     * Keep the callback-first path when there is a callback to dispatch. */
    if ((!is_cb || !sr_thread_has_pending_callbacks(cur_thid)) &&
        vpl_grant_waiters(p, invocation)) sched_preempt_parked(SR_PARK_VPL_GRANTED, end_time, invocation);

    return vpl_wait(s, invocation, end_time, is_cb, 0);
}

static uint32_t h_AllocateVpl(CpuState *s) {
    return allocate_vpl_common(s, 0);
}

static uint32_t h_AllocateVplCB(CpuState *s) {
    return allocate_vpl_common(s, 1);
}

/* pspautotests tests/threads/vpl/free.expected (issue #5681): 0xDEADBEEF is 0x800200D3 with a live
 * pool and with pool 0, so the address comes before the pool; an unknown pool with a readable address
 * is 0x8002019C; NULL, a block freed before, an address 4 bytes beside a block, another pool's block
 * and memory outside the pool are 0x800201B6. Not recorded: an unaligned address (it crashes the PSP)
 * and other addresses outside memory; pool_bad_block answers them by bit 31. */
static uint32_t h_FreeVpl(CpuState *s) {
    if (sched_servicing_interrupts()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    uint32_t addr = A1;
    /* vpl/free.expected "NULL + Invalid": a kernel address is refused before an unknown pool. */
    if (addr & 0x80000000u) return pool_bad_block(addr);
    VplPool *p = vpl_lookup(A0);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    for (int i = 0; i < p->nallocs; ++i) {
        if (p->allocs[i].addr != addr || p->allocs[i].reservation) continue;
        vpl_free_allocation(p, i);
        return vpl_grant_waiters(p, 0u) ? sched_preempt_answer(0u) : 0u;
    }
    return pool_bad_block(addr);
}

/* As h_DeleteFpl: the pool is gone before a waiter wakes with WAIT_DELETE. */
static uint32_t h_DeleteVpl(CpuState *s) {
    VplPool *p = vpl_lookup(A0);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    uint32_t block_uid = p->block_uid;
    uint32_t uid = A0;
    vpl_release(p);
    const uint32_t rc = free_block(block_uid); /* exactly once; unknown/double delete frees nothing */
    int parked = sched_count_waiters(uid);
    sched_wait_cancel_object(uid, SCE_KERNEL_ERROR_WAIT_DELETE);
    return parked ? sched_preempt_answer(rc) : rc;
}

/* sceKernelCancelVpl(vplid, int *numWaitThreads). PSPAutotests tests/threads/vpl/cancel.expected (rev
 * 49ed32cd, recorded on a PSP): 0, the number of waiting threads stored when the pointer is not NULL,
 * every waiter returned WAIT_CANCEL, a stronger one before the cancel returns, and the allocations
 * left as they were; id 0, an invalid id and a deleted one are UNKNOWN_VPLID. An unmapped count
 * pointer is not measured and stops the run by name. */
static uint32_t h_CancelVpl(CpuState *s) {
    const uint32_t uid = A0, nump = A1;
    VplPool *p = vpl_lookup(uid);
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    if (nump && !sr_guest_span_writable(nump, 4u))
        return hle_unmodelled_stop("sceKernelCancelVpl", "with an unwritable count 0x%08x is not measured", nump);
    if (nump) MEM_W32(nump, (uint32_t)p->nwaiters);
    if (!p->nwaiters) return 0;
    p->nwaiters = 0;
    sched_wait_cancel_object(uid, SCE_KERNEL_ERROR_WAIT_CANCEL);
    sched_preempt();
    return 0;
}

static uint32_t h_ReferVplStatus(CpuState *s) {
    VplPool *p = vpl_lookup(A0);
    uint32_t info = A1;
    if (!p) return SCE_KERNEL_ERROR_UNKNOWN_VPLID;
    if (!info || !sr_guest_span_writable(info, 52u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    /* SceKernelVplInfo: size, name[32], attr, poolSize, freeSize, numWaitThreads.
     * pspautotests tests/threads/vpl/refer.expected: an input size of 0 leaves the record
     * untouched (result 0); any other input size writes the 0x34-byte record. poolSize and
     * freeSize follow the PSP-B1-01 accounting above (992 for a 1024-byte pool). */
    if (MEM_R32(info) == 0u) return 0;
    MEM_W32(info + 0, 52u);
    for (uint32_t i = 0; i < 32u; ++i) MEM_W8(info + 4u + i, (uint8_t)p->name[i]);
    MEM_W32(info + 36, p->attr);
    /* hle-async-pools: tiny pools report -24. Never use that word as free space. */
    MEM_W32(info + 40, p->size <= 0x30u ? 0xffffffe8u : vpl_pool_size(p));
    uint32_t free_size = 0;
    for (int i = 0; i < p->nfree; ++i) free_size += p->free[i].size;
    MEM_W32(info + 44, free_size);
    MEM_W32(info + 48, (uint32_t)p->nwaiters);
    return 0;
}
#define TLSPL_BAD_ID 0x800200d3u
/* pspautotests tests/threads/tls/{create,delete,free,refer}.expected */
#define TLSPL_UNKNOWN_ID 0x800201d0u   /* a uid that names no pool */
#define TLSPL_POOL_LIMIT 0x800201d1u   /* the 17th live pool */
#define TLSPL_HELD_BLOCKS 0x800201d2u  /* delete with a block still held */
#define TLSPL_BAD_PARTITION_A 0x800200d1u /* partitions 1, 3, 4 */
#define TLSPL_BAD_PARTITION_B 0x800200d2u /* partitions <= 0, 7..10; alignments that are not powers of two */
#define TLSPL_BAD_SIZE_VALUE 0x800201b7u  /* block size or count of 0 or 0xFFFFFFFF */
#define TLSPL_NO_MEMORY 0x80020190u
#define TLSPL_ILLEGAL_SIZE 0x800201bcu
#define TLSPL_ILLEGAL_ATTR 0x80020191u
#define TLSPL_USER_PARTITION 2u
#define TLSPL_ATTR_WAIT_PRIORITY 0x0100u
#define TLSPL_ATTR_MEM_BOTTOM 0x4000u
#define TLSPL_MAX_ALIGNMENT 256u

TlsplPool s_tlspls[TLSPL_MAX];
static int s_tlspl_highmem_noted;   /* the derived attr 0x4000 placement note has been logged this run */
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_tlspl_highmem_note_reset(void) { s_tlspl_highmem_noted = 0; }
#endif

void tlspl_table_reset(void) {
    for (int i = 0; i < TLSPL_MAX; ++i) free(s_tlspls[i].thread_uids);
    memset(s_tlspls, 0, sizeof(s_tlspls));
}

/* sceKernelGetTlsAddr with an id that names no pool. A PSP's user-mode call first looks for the
 * block the thread already holds, by a pool slot number it takes from the id, and asks the kernel,
 * which checks the whole id, only without one. pspautotests tests/threads/tls/get.expected at
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP), with a block of the pools in slots
 * 0 and 1 held: ids 0 and 1 give slot 0's block, 0xF gives slot 1's, and 0x10, 0x17, 0x18, -1 and
 * 0xDEADBEEF give NULL. The slot number id >> 3, 4 bits wide for the 16 slots, is inferred from
 * those rows. This runtime's pool ids do not carry their slot, so only an id made of nothing but
 * the slot number and the three bits below it is read this way; a larger one that names no pool
 * gives NULL. UNMEASURED: a larger id, such as a deleted pool's, whose slot bits name a slot the
 * thread holds a block of. */
static uint32_t tlspl_held_by_slot_number(uint32_t id) {
    const uint32_t slot = id >> 3, thread_uid = sched_current_uid();
    if (slot >= TLSPL_MAX || !s_tlspls[slot].used || !thread_uid) return 0u;
    const TlsplPool *p = &s_tlspls[slot];
    for (uint32_t i = 0; i < p->num_blocks; ++i)
        if (p->thread_uids[i] == thread_uid) return p->base + i * p->stride;
    return 0u;
}

static TlsplPool *tlspl_find(uint32_t uid) {
    for (int i = 0; i < TLSPL_MAX; ++i)
        if (s_tlspls[i].used && s_tlspls[i].uid == uid) return &s_tlspls[i];
    return NULL;
}

/* The block a thread holds, 0 when it holds none. */
static uint32_t tlspl_held_addr(const TlsplPool *p, uint32_t thread_uid) {
    for (uint32_t i = 0; i < p->num_blocks; ++i)
        if (p->thread_uids[i] == thread_uid) return p->base + i * p->stride;
    return 0u;
}

/* Gives the thread the next free block, cleared, and returns its address; 0 when none is free or
 * its memory is not writable (named on stderr). The search goes on from the block after the last
 * one given out: tests/threads/tls/get.expected "Allocation order" and allocate.expected "Basic" at
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP), where one thread that gets and
 * frees a block of a 3-block pool four times receives blocks 1, 2, 3 and 1. */
static uint32_t tlspl_take_block(TlsplPool *p, uint32_t thread_uid) {
    for (uint32_t n = 0; n < p->num_blocks; ++n) {
        const uint32_t i = (uint32_t)(((uint64_t)p->next_block + n) % p->num_blocks);
        if (p->thread_uids[i]) continue;
        const uint32_t addr = p->base + i * p->stride;
        if (!sr_guest_span_writable(addr, p->block_size)) {
            fprintf(stderr, "TLSPL_MEMORY_UNAVAILABLE: sceKernelGetTlsAddr (0xfa835cde): block 0x%08x "
                            "is not writable\n", addr);
            return 0u;
        }
        (void)sr_guest_fill(addr, 0u, p->block_size);   /* the span is writable, checked above */
        p->thread_uids[i] = thread_uid;
        p->next_block = (i + 1u) % p->num_blocks;
        if (p->free_blocks) --p->free_blocks;
        return addr;
    }
    return 0u;
}

static void tlspl_remove_waiter(TlsplPool *p, int index) {
    p->nwaiters--;
    memmove(&p->waiters[index], &p->waiters[index + 1],
            (size_t)(p->nwaiters - index) * sizeof *p->waiters);
}

/* Hands the free blocks to the waiting threads, first come first served or by priority under
 * attribute 0x100 (tests/threads/tls/priority.expected). The block belongs to the waiter from this
 * moment, before it runs: the status read right after the free there shows no free block and one
 * waiter fewer. Returns 1 when a thread was woken. */
static int tlspl_grant_waiters(TlsplPool *p) {
    int woken = 0;
    while (p->free_blocks && p->nwaiters > 0) {
        uint32_t uids[TLSPL_MAX_WAITERS];
        int indices[TLSPL_MAX_WAITERS], count = 0;
        for (int i = 0; i < p->nwaiters; ++i) {
            SrWaitState state;
            uint32_t owner;
            if (sched_wait_state(p->waiters[i], &state, &owner) && state != SR_WAIT_TERMINAL) {
                uids[count] = owner;
                indices[count++] = i;
            }
        }
        const int pick = pool_pick_waiter(uids, count, p->attr);
        if (pick < 0) break;
        const SrWaitHandle invocation = p->waiters[indices[pick]];
        tlspl_remove_waiter(p, indices[pick]);
        if (!sched_wait_complete(invocation, 0u)) continue;   /* released or ended meanwhile */
        (void)tlspl_take_block(p, uids[pick]);
        woken = 1;
    }
    return woken;
}

/* Wait-invocation detach hook: a call that finished, or whose thread was released, terminated or
 * deleted, leaves the queue. */
int hle_tlspl_detach(SrWaitHandle invocation, uint32_t uid) {
    TlsplPool *p = tlspl_find(uid);
    for (int i = 0; p && i < p->nwaiters; ++i) {
        if (p->waiters[i] == invocation) {
            tlspl_remove_waiter(p, i);
            break;
        }
    }
    return 0;
}

/* Frees the thread's block, if it holds one, for sceKernelFreeTlspl and for a thread that ended
 * (tests/threads/tls/free.expected "Auto free"); the next waiter receives it. Returns 1 when a
 * thread was woken. This can run during thread teardown, so only the caller may preempt. */
int tlspl_release_thread(TlsplPool *p, uint32_t thread_uid) {
    if (!p || !p->used || !thread_uid) return 0;
    for (uint32_t i = 0; i < p->num_blocks; ++i) {
        if (p->thread_uids[i] == thread_uid) {
            p->thread_uids[i] = 0u;
            if (p->free_blocks < p->num_blocks) ++p->free_blocks;
            return tlspl_grant_waiters(p);
        }
    }
    return 0;
}

static uint32_t h_CreateTlspl(CpuState *s) {
    /* a0=name, a1=partition, a2=attr, a3=blockSize, t0=numBlocks, t1=options. */
    char name[32] = {0};
    uint32_t block_size = A3;
    uint32_t num_blocks = stack_arg(s, 0);
    uint32_t options = stack_arg(s, 1);
    uint32_t alignment = 4u;
    /* pspautotests tests/threads/tls/create.expected: a NULL name is 0x80020190; partitions 2 and 6
     * succeed, 1/3/4 answer 0x800200D1 and <=0 / 7..10 answer 0x800200D2; attr 0, 1, 0x100 and 0x4000
     * succeed (other bits 0x80020191); a block size or count of 0 or -1 is 0x800201B7; the options
     * size word is ignored; alignments 0 and the powers of two to 0x10000 succeed and anything else
     * is 0x800200D2; the 17th live pool is 0x800201D1. Partitions 5 and 11+, and alignments above
     * 0x10000, are not measured and keep the old refusal. The attr 0x4000 cell (line 29 at
     * 774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party recording made on a PSP) fixes that
     * the pool is created, reports the attribute and takes its 1024 bytes from the partition; it
     * does not show where the pool lies (see the allocation below).
     * PSP-measured 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md), partition 2,
     * four 0x100-byte blocks, NULL options: a pool without attr 0x4000 lies at the low end of the
     * free memory, directly above a Low block taken before it (tls-addr-normal, tls-place-normal);
     * its status reads size 0x3c, the attribute, the slot index, the block size and counts
     * (tls-status-normal, tls-status-high); a new pool gives out its lowest block first, the second
     * thread's 0x100 above the first's (tls-thread). */
    if (!A0) return TLSPL_NO_MEMORY;
    if (!guest_cstr(A0, name, sizeof(name))) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    int32_t partition = (int32_t)A1;
    if (partition != 2 && partition != 6) {
        if (partition == 1 || partition == 3 || partition == 4) return TLSPL_BAD_PARTITION_A;
        if (partition <= 0 || (partition >= 7 && partition <= 10)) return TLSPL_BAD_PARTITION_B;
        fprintf(stderr, "TLSPL_PARTITION_UNMODELED: sceKernelCreateTlspl partition=%u; in the works (#339)\n", A1);
        return TLSPL_BAD_ID;
    }
    if (A2 & ~(TLSPL_ATTR_WAIT_PRIORITY | TLSPL_ATTR_MEM_BOTTOM | 1u)) return TLSPL_ILLEGAL_ATTR;
    if (block_size == 0u || block_size == 0xffffffffu ||
        num_blocks == 0u || num_blocks == 0xffffffffu) return TLSPL_BAD_SIZE_VALUE;

    if (options) {
        if (!sr_guest_span_readable(options, 8u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        alignment = MEM_R32(options + 4u);
        if (!alignment) alignment = 4u;
    }
    if ((alignment & (alignment - 1u)) != 0u) return TLSPL_BAD_PARTITION_B;
    if (alignment < 4u) alignment = 4u;
    if (alignment > 0x10000u) {
        fprintf(stderr, "TLSPL_ALIGNMENT_UNMODELED: sceKernelCreateTlspl alignment=%u; in the works (#339)\n", alignment);
        return TLSPL_ILLEGAL_SIZE;
    }

    uint64_t stride64 = ((uint64_t)block_size + alignment - 1u) & ~((uint64_t)alignment - 1u);
    uint64_t total64 = stride64 * (uint64_t)num_blocks;
    /* alloc_block rounds to a 256-byte slot using uint32 arithmetic. */
    if (!stride64 || total64 > UINT32_MAX - 0xffu) return TLSPL_ILLEGAL_SIZE;

    TlsplPool *p = NULL;
    for (int i = 0; i < TLSPL_MAX; ++i) {
        if (!s_tlspls[i].used) { p = &s_tlspls[i]; break; }
    }
    if (!p) return TLSPL_POOL_LIMIT;

    uint32_t total_size = (uint32_t)total64;
    /* The partition hands out 0x100-aligned blocks: a larger alignment takes slack, so the base
     * can be rounded up (the PSP's exact placement and slack are not measured). */
    uint64_t slack = alignment > TLSPL_MAX_ALIGNMENT ? alignment : 0u;
    if (total64 + slack > UINT32_MAX - 0xffu) return TLSPL_ILLEGAL_SIZE;
    uint32_t block_uid;
    if (A2 & TLSPL_ATTR_MEM_BOTTOM) {
        /* attr 0x4000 (PSP_TLSPL_ATTR_HIGHMEM in pspautotests tests/threads/tls/shared.h): the
         * pool comes from the top of the partition (alloc_block_high), in either partition layout
         * (#2640). For one pool shape that is PSP-measured 2026-11-17 (PSP-3000,
         * PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md): in partition 2, with the attribute word
         * exactly 0x4000 and NULL options, a pool of four 0x100-byte blocks lies directly below a
         * High block taken before it (tls-addr-high), the next such pool 0x400 below the first
         * (tls-addr-high-2), and a later High block below the pool (tls-place-high).
         * No other pool is in that measurement: another block size or count, an options block,
         * another attribute bit beside 0x4000, partition 6. For those the top is PPSSPP-derived, not
         * PSP-measured: hrydgard/ppsspp 65181eea1deb7361beb3be6062ea98e8427f2786,
         * Core/HLE/sceKernelMemory.cpp, sceKernelCreateTlspl, asks its block allocator for the top
         * when the attribute is set; jpcsp/jpcsp 00ac4d6daedd89c0492093ae83fb0d3d819af414,
         * SceKernelTls, agrees. */
        const int measured_shape = partition == (int32_t)TLSPL_USER_PARTITION && A2 == TLSPL_ATTR_MEM_BOTTOM &&
                                   block_size == 0x100u && num_blocks == 4u && !options;
        if (!measured_shape && !s_tlspl_highmem_noted) {
            s_tlspl_highmem_noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelCreateTlspl "
                            "(NID 0x8daff657) places an attr 0x4000 pool at the top of the partition "
                            "(PSP-measured only for partition 2, four 0x100-byte blocks, no options)\n");
        }
        block_uid = alloc_block_high((uint32_t)(total64 + slack));
    } else {
        block_uid = alloc_block((uint32_t)(total64 + slack));
    }
    if (block_uid == 0xFFFFFFFFu) return TLSPL_NO_MEMORY;
    uint32_t pool_base = (block_addr(block_uid) + (alignment - 1u)) & ~(alignment - 1u);
    uint32_t *thread_uids = (uint32_t *)calloc((size_t)num_blocks, sizeof(*thread_uids));
    if (!thread_uids) {
        (void)free_block(block_uid);
        return TLSPL_NO_MEMORY;
    }

    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->uid = sr_alloc_uid();
    memcpy(p->name, name, sizeof(p->name));
    p->attr = A2;
    p->block_uid = block_uid;
    p->base = pool_base;
    p->block_size = block_size;
    p->stride = (uint32_t)stride64;
    p->num_blocks = num_blocks;
    p->total_size = total_size;
    p->free_blocks = num_blocks;
    p->thread_uids = thread_uids;
    (void)A1; /* The runtime currently exposes one user partition. */
    return p->uid;
}

static uint32_t h_DeleteTlspl(CpuState *s) {
    TlsplPool *p = tlspl_find(A0);
    if (!p) return TLSPL_UNKNOWN_ID;
    /* pspautotests tests/threads/tls/delete.expected (recorded on a PSP): a pool whose block another
     * thread holds answers 0x800201D2 ("Waits (2 slots)", "(3 slots)"). The caller's own block does
     * not keep the pool ("Waits (1 slot)": 0 with the caller holding the only block), and the
     * waiting threads then get no block: each sceKernelGetTlsAddr returns NULL. */
    const uint32_t thread_uid = sched_current_uid();
    for (uint32_t i = 0; i < p->num_blocks; ++i)
        if (p->thread_uids[i] && p->thread_uids[i] != thread_uid) return TLSPL_HELD_BLOCKS;
    const uint32_t uid = A0, block_uid = p->block_uid;
    free(p->thread_uids);
    memset(p, 0, sizeof(*p));
    const uint32_t rc = free_block(block_uid);
    if (sched_count_waiters(uid)) {
        sched_wait_cancel_object(uid, SCE_KERNEL_ERROR_WAIT_DELETE);
        return sched_preempt_answer(rc);
    }
    return rc;
}

static uint32_t h_FreeTlspl(CpuState *s) {
    /* pspautotests tests/threads/tls/free.expected: an unknown uid is 0x800201D0; "Twice" (a second
     * free by the thread that already freed) is OK, so a free by a thread holding nothing answers 0;
     * the block is cleared on free ("After free: 00000000"). */
    TlsplPool *p = tlspl_find(A0);
    if (!p) return TLSPL_UNKNOWN_ID;
    uint32_t thread_uid = sched_current_uid();
    if (!thread_uid) return TLSPL_BAD_ID;
    const uint32_t addr = tlspl_held_addr(p, thread_uid);
    if (addr) {
        /* sceKernelGetTlsAddr checked this span writable before it handed the block out,
         * and sr_guest_fill's range check is no stricter, so the fill cannot be refused. */
        (void)sr_guest_fill(addr, 0u, p->block_size);
        if (tlspl_release_thread(p, thread_uid)) return sched_preempt_answer(0u);
    }
    return 0;
}

/* The wait of sceKernelGetTlsAddr once its record stands. `restored`: a direct save state put the thread
 * back inside the block, which has just ended. Only a handed-over block (0), a delete, a release or the
 * thread's own end completes the wait; any other wake finds no result and waits again. */
static uint32_t tlspl_wait(uint32_t uid, SrWaitHandle invocation, int restored) {
    uint32_t result;
    if (restored) {
        uint64_t words[SR_PARK_WORDS];
        (void)sched_finish_parked_wait_block(0, words, &invocation);
    }
    while (!sched_wait_take_result(invocation, &result)) {
        sched_park_next_block(SR_PARK_TLSPL, 0u, 0u);
        (void)sched_wait_block(invocation, 0u, 0);
    }
    /* The block is this thread's until the thread gives it back or ends, whatever a stronger one does now. */
    const TlsplPool *p = tlspl_find(uid);
    const uint32_t answer = result == 0u && p ? tlspl_held_addr(p, sched_current_uid()) : 0u;
    return sched_wait_finish(invocation) ? sched_preempt_answer(answer) : answer;
}
uint32_t hle_tlspl_wait_restored(CpuState *s) { return tlspl_wait(A0, 0u, 1); }

/* sceKernelGetTlsAddr(uid): the calling thread's block, or NULL. A thread that holds none takes the
 * next free block, and waits while every block is held, until another thread frees one or ends
 * (tests/threads/tls/priority.expected, free.expected and allocate.expected "Waiting"). On a PSP the
 * call is a user-mode wrapper that keeps the address a thread holds and asks the kernel
 * (_sceKernelAllocateTlspl) only without one; allocate.expected records the kernel's codes, and
 * delete.expected that the wrapper answers NULL when that call fails. With interrupts or dispatch
 * disabled the kernel call fails with CAN_NOT_WAIT (0x800201A7) even when a block is free
 * (allocate.expected "Dispatch"), so NULL is answered there too, and reported.
 * UNMEASURED: the wait type sceKernelReferThreadStatus shows during the wait; none is set here. */
static uint32_t h_GetTlsAddr(CpuState *s) {
    TlsplPool *p = tlspl_find(A0);
    if (!p) return tlspl_held_by_slot_number(A0);
    uint32_t thread_uid = sched_current_uid();
    if (!thread_uid) {
        fprintf(stderr, "TLSPL_CURRENT_THREAD_UNAVAILABLE: sceKernelGetTlsAddr (0xfa835cde); in the works (#339)\n");
        return 0u;
    }

    const uint32_t held = tlspl_held_addr(p, thread_uid);
    if (held) return held;
    if (!sched_wait_permitted()) {
        fprintf(stderr, "TLSPL_CAN_NOT_WAIT: sceKernelGetTlsAddr (0xfa835cde) with interrupts or "
                        "dispatch disabled returns NULL\n");
        return 0u;
    }
    if (p->free_blocks) return tlspl_take_block(p, thread_uid);

    const uint32_t uid = A0;
    const SrWaitHandle invocation = p->nwaiters < TLSPL_MAX_WAITERS
                                        ? sched_wait_begin(uid, 0u, 0, hle_tlspl_detach) : 0u;
    if (!invocation)
        return hle_unmodelled_stop("sceKernelGetTlsAddr", "cannot record another waiting thread");
    p->waiters[p->nwaiters++] = invocation;
    return tlspl_wait(uid, invocation, 0);
}

/* pspautotests threads/tls/allocate and timeout. Unlike GetTlsAddr, the kernel
 * call checks dispatch even for an existing block and returns the wait error.
 * INFERRED: an interrupt handler gets what the other waits answer there (hle_wait_refused), and a delete leaves the
 * time that was left, as threads/fpl/delete.expected records it for the fixed pools. A release is not recorded for
 * any pool and leaves the timeout alone, as there. An address that is NULL or not mapped stops the run by name. */
static uint32_t h_AllocateTlspl(CpuState *s) {
    const uint32_t uid = A0, out = A1, timeout = A2;
    if ((out | timeout) & 0x80000000u) return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (!out || !sr_guest_span_writable(out, 4u) ||
        (timeout && (!sr_guest_span_readable(timeout, 4u) || !sr_guest_span_writable(timeout, 4u))))
        return hle_unmodelled_stop("_sceKernelAllocateTlspl",
                                   "with the address 0x%08x and the timeout 0x%08x is not measured", out, timeout);
    TlsplPool *p = tlspl_find(uid);
    if (!p) return TLSPL_UNKNOWN_ID;
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    const uint32_t owner = sched_current_uid();
    if (!owner) return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
    uint32_t addr = tlspl_held_addr(p, owner);
    if (!addr && p->free_blocks) {
        addr = tlspl_take_block(p, owner);
        if (!addr) return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    if (addr) {
        MEM_W32(out, addr);
        return 0;
    }
    const uint32_t requested = timeout ? MEM_R32(timeout) : 0;
    if (timeout && requested <= 1) return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    sched_vtime_refresh();
    const uint64_t deadline = timeout ? sched_vtime_deadline_after(requested) : 0;
    const uint64_t delay = timeout ? wait_timing_timeout_us(requested) : 0;
    const uint64_t end = sched_vtime_deadline_after(delay > UINT32_MAX ? UINT32_MAX : delay);
    SrWaitHandle wait = p->nwaiters < TLSPL_MAX_WAITERS ? sched_wait_begin(uid, deadline, 0, hle_tlspl_detach) : 0;
    if (!wait) return hle_unmodelled_stop("_sceKernelAllocateTlspl", "cannot record another waiting thread");
    p->waiters[p->nwaiters++] = wait;
    uint32_t result;
    while (!sched_wait_take_result(wait, &result)) {
        uint64_t now = sched_vtime_us();
        if (timeout && now >= end) {
            result = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
            break;
        }
        (void)sched_wait_block(wait, timeout ? (uint32_t)(end - now) : 0, timeout != 0);
    }
    if (!sr_guest_span_writable(out, 4u) || (timeout && !sr_guest_span_writable(timeout, 4u))) {
        result = HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    } else if (result == 0) {
        p = tlspl_find(uid);
        addr = p ? tlspl_held_addr(p, owner) : 0;
        if (!addr) result = SCE_KERNEL_ERROR_WAIT_DELETE;
        else {
            MEM_W32(out, addr);
            if (timeout) MEM_W32(timeout, sched_wait_time_left(wait));
        }
    } else if (timeout && result == SCE_KERNEL_ERROR_WAIT_TIMEOUT) {
        MEM_W32(timeout, 0);
    } else if (timeout && result == SCE_KERNEL_ERROR_WAIT_DELETE) {
        MEM_W32(timeout, sched_wait_time_left(wait));
    }
    return sched_wait_finish(wait) ? sched_preempt_answer(result) : result;
}

static uint32_t h_ReferTlsplStatus(CpuState *s) {
    TlsplPool *p = tlspl_find(A0);
    uint32_t info = A1;
    if (!p) return TLSPL_UNKNOWN_ID;
    if (!info || !sr_guest_span_writable(info, 60u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    /* SceKernelTlsplInfo: size, name[32], attr, index, blockSize, totalBlocks, freeBlocks,
     * numWaitThreads (pspautotests tests/threads/tls/refer.expected, size=60). An input size of 0
     * leaves the record untouched (result 0); any other input size writes all 0x3c bytes. index is
     * the pool's slot number (tls/create.expected: the 16th live pool reads index=15). */
    if (MEM_R32(info) == 0u) return 0;
    MEM_W32(info + 0u, 60u);
    for (uint32_t i = 0; i < sizeof(p->name); ++i) MEM_W8(info + 4u + i, (uint8_t)p->name[i]);
    MEM_W32(info + 36u, p->attr);
    MEM_W32(info + 40u, (uint32_t)(p - s_tlspls));
    MEM_W32(info + 44u, p->block_size);
    MEM_W32(info + 48u, p->num_blocks);
    MEM_W32(info + 52u, p->free_blocks);
    MEM_W32(info + 56u, (uint32_t)p->nwaiters);
    return 0;
}

/* The lock sceKernelVolatileMemLock and TryLock take and sceKernelVolatileMemUnlock releases:
 * one lock over the 4 MiB volatile region at 0x08400000 (#1383).
 *
 * Measured on PSP-3000 6.6.1: Lock on a free lock returns 0 and writes the address 0x08400000 and
 * the size 4 MiB; Unlock with nothing locked returns 0x800201ae (the raw value; the PSPSDK names
 * it SCE_KERNEL_ERROR_SEMA_OVF); Unlock while the lock is held returns 0 and releases it
 * (2026-10-21, probe CASE=fake-success, #1135). While the lock is held, TryLock returns
 * 0x802b0200 and writes neither output (2026-10-22, PR #1153, #1190).
 *
 * PSPAutotests tests/intr/waits.expected (hardware-generated; src/rt/intr_conformance.h cites each
 * line): Lock returns CAN_NOT_WAIT with interrupts or dispatch disabled, whether the lock is free
 * or held (L290-L293), and ILLEGAL_CONTEXT from an interrupt handler while it is free (L412), so
 * both contexts are checked before the lock state.
 *
 * Contract (#1383): Lock while the lock is held blocks through the scheduler's wait-invocation
 * substrate and waiters queue in FIFO order. Unlock hands the lock to the first queued waiter
 * whose wait is still live, writes that waiter's address and size outputs and completes its wait
 * with 0.
 *
 * Project choices, UNMEASURED on hardware:
 *  - Lock and TryLock accept only type 0: types 1, 2 and -1 answer INVALID_MODE (0x80000107) and
 *    write neither output, Lock as TryLock, while the lock is free (measured on a PSP-3000 6.61 by
 *    PSP-KERNEL-SEM-001 vmem-trylock-type-* and vmem-lock-type-1, 2026-10-31, probe 0c3cf0da). The
 *    type is checked first; its order against the other checks is UNMEASURED.
 *  - Unlock takes the same mode argument: pspautotests tests/power/volatile/unlock.expected
 *    "Modes" (recorded on a PSP) answers 0x80000107 for -2, -1, 1..7, 0x10, 0x100, 0x1000 and
 *    0x7FFFFFFF and 0 for mode 0; a refused Unlock leaves the lock held. The mode is checked
 *    before the not-locked 0x800201ae; the file does not measure that order (UNMEASURED).
 *  - The lock has no owning thread: Unlock from any thread releases it, as the semaphore overflow
 *    code above suggests (an inference). Terminating or deleting the thread that took the lock
 *    therefore leaves it held. A waiting thread that is terminated, deleted or released by
 *    sceKernelReleaseWaitThread leaves the queue through its wait invocation's detach hook and is
 *    never handed the lock.
 *  - Output spans are validated before anything is written or queued (ILLEGAL_ADDR for an
 *    unwritable non-NULL span); NULL outputs are tolerated. CAN_NOT_WAIT and ILLEGAL_CONTEXT write
 *    no output. A blocked Lock latches no ReferThreadStatus wait type.
 *
 * The region is partition 5 of the guest-memory model (volatile_part_alloc), with its own
 * allocator. The lock does not reserve it against that allocator: pspautotests
 * tests/sysmem/volatile.expected (f573fe8c, recorded on a PSP) allocates partition-5 blocks with
 * the lock free and creates pools there while holding it, so neither waits on the other. */
#define VOLATILE_MEM_BASE      0x08400000u
#define VOLATILE_MEM_SIZE      0x00400000u
#define VOLATILE_MEM_WAIT_OBJ  0x564d454du   /* "VMEM": the scheduler object a blocked Lock waits on */
#define VOLATILE_MEM_HELD      0x802b0200u   /* TryLock while held (measured) */
#define VOLATILE_MEM_NOT_HELD  0x800201aeu   /* Unlock with nothing held (measured) */

typedef struct {
    SrWaitHandle invocation;
    uint32_t addr_out, size_out;
} VolatileMemWaiter;

int s_volatile_locked = 0;
static VolatileMemWaiter *s_volatile_waiters;    /* FIFO: index 0 is the oldest waiter */
static size_t s_volatile_wait_count, s_volatile_wait_cap;

#define VOLATILE_MEM_INVALID_MODE 0x80000107u   /* SCE_KERNEL_ERROR_INVALID_MODE (measured) */

/* Both complete non-NULL output spans are checked before either one is written. */
static int volatile_mem_outputs_writable(uint32_t addr_out, uint32_t size_out) {
    return (!addr_out || sr_guest_span_writable(addr_out, 4u)) &&
           (!size_out || sr_guest_span_writable(size_out, 4u));
}

static void volatile_mem_take(uint32_t addr_out, uint32_t size_out) {
    s_volatile_locked = 1;
    if (addr_out) MEM_W32(addr_out, VOLATILE_MEM_BASE);
    if (size_out) MEM_W32(size_out, VOLATILE_MEM_SIZE);
}

static void volatile_mem_remove_waiter(size_t i) {
    memmove(&s_volatile_waiters[i], &s_volatile_waiters[i + 1u],
            (s_volatile_wait_count - i - 1u) * sizeof(*s_volatile_waiters));
    s_volatile_wait_count--;
}

static int volatile_mem_enqueue(SrWaitHandle invocation, uint32_t addr_out, uint32_t size_out) {
    if (s_volatile_wait_count == s_volatile_wait_cap) {
        size_t next = s_volatile_wait_cap ? s_volatile_wait_cap * 2u : 4u;
        if (next > SIZE_MAX / sizeof(*s_volatile_waiters)) return 0;
        VolatileMemWaiter *grown =
            (VolatileMemWaiter *)realloc(s_volatile_waiters, next * sizeof(*grown));
        if (!grown) return 0;
        s_volatile_waiters = grown;
        s_volatile_wait_cap = next;
    }
    VolatileMemWaiter *w = &s_volatile_waiters[s_volatile_wait_count++];
    w->invocation = invocation;
    w->addr_out = addr_out;
    w->size_out = size_out;
    return 1;
}

/* Wait-invocation detach hook: a waiter that finished, or whose thread was terminated, deleted
 * or released, leaves the queue. The lock state does not change, so nobody is notified. */
int hle_volatile_detach(SrWaitHandle invocation, uint32_t object) {
    (void)object;
    for (size_t i = 0; i < s_volatile_wait_count; i++) {
        if (s_volatile_waiters[i].invocation == invocation) {
            volatile_mem_remove_waiter(i);
            break;
        }
    }
    return 0;
}

/* Hand the free lock to the oldest waiter whose wait is still live. Its output spans are
 * validated again before the grant; a waiter whose spans fail gets the ILLEGAL_ADDR Lock gives at
 * entry and the next waiter is tried. Returns 1 when a waiter now holds the lock. */
static int volatile_mem_grant_next(void) {
    while (s_volatile_wait_count > 0u) {
        VolatileMemWaiter w = s_volatile_waiters[0];
        volatile_mem_remove_waiter(0);
        if (!volatile_mem_outputs_writable(w.addr_out, w.size_out)) {
            (void)sched_wait_complete(w.invocation, SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            continue;
        }
        if (!sched_wait_complete(w.invocation, 0u)) continue;  /* released, terminated, deleted */
        volatile_mem_take(w.addr_out, w.size_out);
        return 1;
    }
    return 0;
}

/* Only Unlock's grant (0), a span refusal or a release, termination or deletion completes
 * this invocation; any other wake finds no result and waits again. */
static uint32_t volatile_mem_wait(SrWaitHandle invocation) {
    uint32_t result;
    while (!sched_wait_take_result(invocation, &result)) {
        sched_park_next_block(SR_PARK_VOLATILE, 0u, 0u);
        (void)sched_wait_block(invocation, 0u, 0);
    }
    return sched_wait_finish(invocation) ? sched_preempt_answer(result) : result;
}
uint32_t hle_volatile_wait_restored(void) {
    uint64_t words[SR_PARK_WORDS];
    SrWaitHandle invocation;
    (void)sched_finish_parked_wait_block(0, words, &invocation);
    return volatile_mem_wait(invocation);
}

uint32_t h_VolatileMemLock(CpuState *s) {
    if (A0 != 0u) return VOLATILE_MEM_INVALID_MODE;
    if (sched_is_intr_context()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;   /* L412 */
    if (!sched_wait_permitted()) return SCE_KERNEL_ERROR_CAN_NOT_WAIT;      /* L290-L293 */
    if (!volatile_mem_outputs_writable(A1, A2)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (!s_volatile_locked) {
        volatile_mem_take(A1, A2);
        return 0;
    }

    SrWaitHandle invocation = sched_wait_begin(VOLATILE_MEM_WAIT_OBJ, 0u, 0, hle_volatile_detach);
    if (!invocation) return HLE_KERNEL_ERROR_NO_MEMORY;
    if (!volatile_mem_enqueue(invocation, A1, A2)) {
        (void)sched_wait_finish(invocation);
        return HLE_KERNEL_ERROR_NO_MEMORY;
    }
    return volatile_mem_wait(invocation);
}

uint32_t h_VolatileMemTryLock(CpuState *s) {
    if (A0 != 0u) return VOLATILE_MEM_INVALID_MODE;
    if (s_volatile_locked) return VOLATILE_MEM_HELD;
    if (!volatile_mem_outputs_writable(A1, A2)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    volatile_mem_take(A1, A2);
    return 0;
}

uint32_t h_VolatileMemUnlock(CpuState *s) {
    if (A0 != 0u) return VOLATILE_MEM_INVALID_MODE;   /* unlock.expected "Modes" */
    if (!s_volatile_locked) return VOLATILE_MEM_NOT_HELD;
    s_volatile_locked = 0;
    return volatile_mem_grant_next() ? sched_preempt_answer(0u) : 0u;   /* a stronger new holder runs now */
}

/* ---- direct save states (state_direct.h) ---- */

/* `count` items of a host array: saved, or put into a new array with room for `room`. */
void *hle_state_array(SrStateIo *io, void *items, uint64_t count, uint64_t room, size_t item_size) {
    if (io->failed) return io->loading ? NULL : items;
    if (io->loading) {
        items = NULL;
        if (count > (io->in_len - io->in_pos) / item_size || room > SIZE_MAX / 2u / item_size) {
            sr_state_fail(io, "a pool's table does not fit the segment");
            return NULL;
        }
        if (room && !(items = calloc((size_t)room, item_size))) {
            sr_state_fail(io, "out of memory");
            return NULL;
        }
    }
    if (count) sr_state_bytes(io, items, (size_t)count * item_size);
    return items;
}

static int pool_state_waits(SrWaitHandle invocation) {
    SrWaitState state;
    uint32_t owner;
    return sched_wait_state(invocation, &state, &owner);
}

/* A record without its host arrays, which follow it. The slot is one a load has just made. */
static void fpl_state_walk(SrStateIo *io, FplPool *p) {
    FplPool v = *p;
    v.free_blocks = NULL;
    v.allocated = NULL;
    SR_STATE_FIELD(io, v);
    if (io->failed) return;
    if (v.free_blocks || v.allocated ||   /* the host's, never a file's */
        (v.used && (v.nblocks <= 0 || v.nfree < 0 || v.nfree > v.nblocks || v.nwaiters < 0 ||
                    v.nwaiters > FPL_MAX_WAITERS || v.stride == 0u || v.free_head < 0 || v.free_head >= v.nblocks || v.base > v.cur || v.cur > v.end ||
                    memchr(v.name, 0, sizeof v.name) == NULL))) {
        sr_state_fail(io, "a fixed pool's counts, bounds or name are not one's");
        return;
    }
    if (io->loading) *p = v;
    if (!v.used) return;
    p->free_blocks = (uint32_t *)hle_state_array(io, p->free_blocks, (uint32_t)v.nblocks, (uint32_t)v.nblocks,
                                                  sizeof(*p->free_blocks));
    p->allocated = (uint8_t *)hle_state_array(io, p->allocated, (uint32_t)v.nblocks, (uint32_t)v.nblocks,
                                               sizeof(*p->allocated));
}

static void vpl_state_walk(SrStateIo *io, VplPool *p) {
    VplPool v = *p;
    v.free = NULL;
    v.allocs = NULL;
    SR_STATE_FIELD(io, v);
    if (io->failed) return;
    int good = !v.free && !v.allocs;   /* the host's, never a file's */
    if (good && v.used) {
        const uint32_t most = 2u * (v.size / 16u + 16u);   /* what the arrays grow to (vpl_reserve) */
        good = v.nfree >= 0 && v.nfree <= v.free_cap && (uint32_t)v.free_cap <= most && v.nallocs >= 0 &&
               v.next_free >= 0 && (v.next_free == 0 || v.next_free < v.nfree) &&
               v.nallocs <= v.allocs_cap && (uint32_t)v.allocs_cap <= most && v.nwaiters >= 0 &&
               v.nwaiters <= VPL_MAX_WAITERS && memchr(v.name, 0, sizeof v.name) != NULL;
        for (int i = 0; good && i < v.nwaiters; i++) good = pool_state_waits(v.waiters[i].invocation);
    }
    if (!good) {
        sr_state_fail(io, "a variable pool's counts, waiters or name are not one's");
        return;
    }
    if (io->loading) *p = v;
    if (!v.used) return;
    p->free = (VplSpan *)hle_state_array(io, p->free, (uint32_t)v.nfree, (uint32_t)v.free_cap, sizeof(*p->free));
    p->allocs = (VplAlloc *)hle_state_array(io, p->allocs, (uint32_t)v.nallocs, (uint32_t)v.allocs_cap,
                                             sizeof(*p->allocs));
}

static void tlspl_state_walk(SrStateIo *io, TlsplPool *p) {
    TlsplPool v = *p;
    v.thread_uids = NULL;
    SR_STATE_FIELD(io, v);
    if (io->failed) return;
    int good = !v.thread_uids &&   /* the host's, never a file's */
               (!v.used || (v.num_blocks != 0u && v.free_blocks <= v.num_blocks && v.next_block < v.num_blocks &&
                            v.nwaiters >= 0 && v.nwaiters <= TLSPL_MAX_WAITERS &&
                            memchr(v.name, 0, sizeof v.name) != NULL));
    for (int k = 0; good && v.used && k < v.nwaiters; k++) good = pool_state_waits(v.waiters[k]);
    if (!good) {
        sr_state_fail(io, "a thread-local pool's counts, waiters or name are not one's");
        return;
    }
    if (io->loading) {
        free(p->thread_uids);
        *p = v;
    }
    if (v.used)
        p->thread_uids = (uint32_t *)hle_state_array(io, p->thread_uids, v.num_blocks, v.num_blocks,
                                                     sizeof(*v.thread_uids));
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Whether a state takes the variable pool `uid` with this block to look at first. */
int sr_hle_test_vpl_next_free_held(uint32_t uid, int next_free) {
    VplPool *p = vpl_lookup(uid);
    const int before = p->next_free;
    SrStateIo saved = {0};
    p->next_free = next_free;
    vpl_state_walk(&saved, p);
    p->next_free = before;
    free(saved.out);
    return !saved.failed;
}
/* How many of the five host pointers in the records of unused pools a load takes from the state. */
int sr_hle_test_pool_pointers_loaded(void) {
    static const struct { int kind; size_t at; } cell[] = {
        {0, offsetof(FplPool, free_blocks)}, {0, offsetof(FplPool, allocated)}, {1, offsetof(VplPool, free)},
        {1, offsetof(VplPool, allocs)}, {2, offsetof(TlsplPool, thread_uids)},
    };
    int taken = 0;
    for (size_t i = 0; i < sizeof cell / sizeof cell[0]; i++) {
        FplPool fixed = {0};
        VplPool variable = {0};
        TlsplPool local = {0};
        SrStateIo io = {0};
        for (int loading = 0; loading < 2; loading++) {
            if (loading) {
                io.out[cell[i].at] = 1u;
                io = (SrStateIo){.loading = 1, .in = io.out, .in_len = io.out_len, .out = io.out};
            }
            if (cell[i].kind == 0) fpl_state_walk(&io, &fixed);
            else if (cell[i].kind == 1) vpl_state_walk(&io, &variable);
            else tlspl_state_walk(&io, &local);
        }
        taken += !io.failed;
        free(io.out);
    }
    return taken;
}
#endif

void hle_pool_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_memory_blocks);
    uint64_t fpls = fpl_slot_count(), vpls = vpl_slot_count();
    SR_STATE_FIELD(io, fpls);
    SR_STATE_FIELD(io, vpls);
    if (io->failed) return;
    if (io->loading) {
        const size_t left = io->in_len - io->in_pos;
        if (fpls > left / sizeof(FplPool) || vpls > left / sizeof(VplPool)) {
            sr_state_fail(io, "%llu and %llu pools do not fit the segment", (unsigned long long)fpls,
                          (unsigned long long)vpls);
            return;
        }
        fpl_table_reset();
        vpl_table_reset();
        /* A table grows once none of its slots is free. */
        while (fpl_slot_count() < fpls) fpl_new_slot()->used = 1;
        while (vpl_slot_count() < vpls) vpl_new_slot()->used = 1;
        if (fpl_slot_count() != fpls || vpl_slot_count() != vpls) {
            sr_state_fail(io, "a pool table of that size is not one");
            return;
        }
    }
    for (size_t i = 0; i < fpls && !io->failed; i++) fpl_state_walk(io, fpl_slot(i));
    for (size_t i = 0; i < vpls && !io->failed; i++) vpl_state_walk(io, vpl_slot(i));
    for (int i = 0; i < TLSPL_MAX && !io->failed; i++) tlspl_state_walk(io, &s_tlspls[i]);
    SR_STATE_FIELD(io, s_volatile_locked);
    uint64_t waiting = s_volatile_wait_count, room = s_volatile_wait_cap;
    SR_STATE_FIELD(io, waiting);
    SR_STATE_FIELD(io, room);
    if (!io->failed && (waiting > room || room > 4u * SR_STATE_MAX_THREADS))
        sr_state_fail(io, "%llu threads wait for the volatile region", (unsigned long long)waiting);
    VolatileMemWaiter *list = (VolatileMemWaiter *)hle_state_array(io, s_volatile_waiters, waiting, room, sizeof(*list));
    if (io->loading) {
        free(s_volatile_waiters);
        s_volatile_waiters = list;
        s_volatile_wait_count = io->failed ? 0u : (size_t)waiting;
        s_volatile_wait_cap = io->failed ? 0u : (size_t)room;
    }
    for (size_t i = 0; i < s_volatile_wait_count && !io->failed; i++)
        if (!pool_state_waits(s_volatile_waiters[i].invocation))
            sr_state_fail(io, "a thread queued for the volatile region does not wait");
}

/* Test-only: forget the lock and its queue. Waits still parked on it belong to fixture threads
 * the caller is discarding. */
void sr_hle_test_volatile_mem_reset(void) {
    s_volatile_locked = 0;
    free(s_volatile_waiters);
    s_volatile_waiters = NULL;
    s_volatile_wait_count = 0u;
    s_volatile_wait_cap = 0u;
}

/* sceKernelDevkitVersion (0x3fc9ae6a): one definition reached by both sr_hle_init() branches, so the
 * executable harness dispatches the production mapping (the production-only list did not reach it).
 * PSP-3000 6.61 oracle 2026-10-15, record PSP-SYSTEM-001 (case model-profile). */
void hle_register_devkit_version_handler(void) {
    sr_hle_register(0x3fc9ae6a, "sceKernelDevkitVersion", h_KernelDevkitVersion);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_kernel_memory(void) {
    sr_hle_register(0x50f61d8a, "sceKernelFreeMemoryBlock", h_FreeMemoryBlock);
    sr_hle_register(0xdb83a952, "sceKernelGetMemoryBlockAddr", h_GetMemoryBlockAddr);
    sr_hle_register(0xfe707fdf, "sceKernelAllocMemoryBlock", h_AllocMemoryBlock);
    sr_hle_register(0x342061e5, "sceKernelSetCompiledSdkVersion370", h_SetCompiledSdkVersion);
    sr_hle_register(0x315ad3a0u, "sceKernelSetCompiledSdkVersion380_390", h_SetCompiledSdkVersion);
    sr_hle_register(0x057e7380u, "sceKernelSetCompiledSdkVersion401_402", h_SetCompiledSdkVersion);
    sr_hle_register(0x7893f79au, "sceKernelSetCompiledSdkVersion507", h_SetCompiledSdkVersion);
    sr_hle_register(0xfc114573u, "sceKernelGetCompiledSdkVersion", h_GetCompiledSdkVersion);
}

/* From hle_register_partition_savedata_handlers(). */
void hle_register_partition_savedata_kernel_memory(void) {
    sr_hle_register(0x237dbd4f, "sceKernelAllocPartitionMemory", h_AllocPartitionMemory);
    sr_hle_register(0x9d9a5ba1, "sceKernelGetBlockHeadAddr", h_GetBlockHeadAddr);
    sr_hle_register(0xb6d61d02, "sceKernelFreePartitionMemory", h_FreePartitionMemory);
    sr_hle_register(0xacbd88cau, "sceKernelTotalMemSize", h_TotalMemSize);
    sr_hle_register(0xf919f628, "sceKernelTotalFreeMemSize", h_TotalFreeMemSize);
    sr_hle_register(0xa291f107, "sceKernelMaxFreeMemSize", h_MaxFreeMemSize);
}

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_kernel_memory_1(void) {
    sr_hle_register(0x8daff657, "sceKernelCreateTlspl", h_CreateTlspl);
    sr_hle_register(0x32bf938e, "sceKernelDeleteTlspl", h_DeleteTlspl);
    sr_hle_register(0x4a719fb2, "sceKernelFreeTlspl", h_FreeTlspl);
    sr_hle_register(0x721067f3, "sceKernelReferTlsplStatus", h_ReferTlsplStatus);
    sr_hle_register(0x65f54ffbu, "_sceKernelAllocateTlspl", h_AllocateTlspl);
    sr_hle_register(0xfa835cde, "sceKernelGetTlsAddr", h_GetTlsAddr);
    sr_hle_register(0xc07bb470, "sceKernelCreateFpl", h_CreateFpl);
    sr_hle_register(0xd979e9bf, "sceKernelAllocateFpl", h_AllocateFpl);
    sr_hle_register(0xe7282cb6, "sceKernelAllocateFplCB", h_AllocateFplCB);
    sr_hle_register(0xf6414a71, "sceKernelFreeFpl", h_FreeFpl);
    sr_hle_register(0xa8aa591fu, "sceKernelCancelFpl", h_CancelFpl);
    /* Not a matrix NID -- waits.cpp never probes a Try form. It is here so the
     * selftest can pin, through production dispatch, that splitting the blocking
     * Allocate forms off this handler left it alone. Registered by this same
     * helper in both builds, so the production mapping is unchanged. */
    sr_hle_register(0x623ae665, "sceKernelTryAllocateFpl", h_TryAllocateFpl);
    /* Same reason: the selftest deletes the pools it creates. */
    sr_hle_register(0xed1410e0, "sceKernelDeleteFpl", h_DeleteFpl);
    sr_hle_register(0xd8199e4c, "sceKernelReferFplStatus", h_ReferFplStatus);
    /* VPL set (PSP_INTR_WAITS_MATRIX.md PR-G coverage rows; blocking AllocateVpl
     * forms registered with fiber wait queues). */
    sr_hle_register(0x56c039b5, "sceKernelCreateVpl", h_CreateVpl);
    sr_hle_register(0x89b3d48c, "sceKernelDeleteVpl", h_DeleteVpl);
    sr_hle_register(0xaf36d708, "sceKernelTryAllocateVpl", h_TryAllocateVpl);
    sr_hle_register(0xbed27435, "sceKernelAllocateVpl", h_AllocateVpl);
    sr_hle_register(0xec0a693f, "sceKernelAllocateVplCB", h_AllocateVplCB);
    sr_hle_register(0xb736e9ff, "sceKernelFreeVpl", h_FreeVpl);
    sr_hle_register(0x1d371b8au, "sceKernelCancelVpl", h_CancelVpl);
    sr_hle_register(0x39810265, "sceKernelReferVplStatus", h_ReferVplStatus);
}

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_kernel_memory_2(void) {
    sr_hle_register(0x3e0271d3, "sceKernelVolatileMemLock", h_VolatileMemLock);
    sr_hle_register(0xa14f40b2, "sceKernelVolatileMemTryLock", h_VolatileMemTryLock);
    sr_hle_register(0xa569e425, "sceKernelVolatileMemUnlock", h_VolatileMemUnlock);
}

#ifndef SR_MPEG_MEDIA_SELFTEST
#ifndef SR_HLE_THREAD_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_memory_1(void) {
    sr_hle_register(0x7591c7db, "sceKernelSetCompiledSdkVersion", h_SetCompiledSdkVersion);
    sr_hle_register(0x35669d4c, "sceKernelSetCompiledSdkVersion600_602", h_SetCompiledSdkVersion);
    sr_hle_register(0x91de343c, "sceKernelSetCompiledSdkVersion500_505", h_SetCompiledSdkVersion);
    sr_hle_register(0xebd5c3e6, "sceKernelSetCompiledSdkVersion395", h_SetCompiledSdkVersion);
    sr_hle_register(0x358ca1bb, "sceKernelSetCompiledSdkVersion606", h_SetCompiledSdkVersion);
    sr_hle_register(0xf77d77cb, "sceKernelSetCompilerVersion", h_SetCompiledSdkVersion);
}
#endif
#endif

#ifndef SR_MPEG_MEDIA_SELFTEST
#ifndef SR_HLE_THREAD_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_memory_2(void) {
    sr_hle_register(0x1b4217bc, "sceKernelSetCompiledSdkVersion603_605", h_SetCompiledSdkVersion);
}
#endif
#endif
