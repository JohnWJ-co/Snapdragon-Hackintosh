// SPDX-License-Identifier: MIT
// Host unit test for patches/xnu-x1e/0047-x1e-large-anon-mmap-natural-align.patch.
//
/*
 * Build & run (patched, must PASS under ASan+UBSan):
 *   gcc -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined  *     tools/stage1-kc/test_x1e_mmap_align.c -o /tmp/test_x1e_mmap_align && /tmp/test_x1e_mmap_align
 *
 * Build & run (unpatched baseline simulation, must FAIL on T1):
 *   gcc -std=c11 -O1 -Wall -Wextra -Werror -DX1E_MMAP_ALIGN_UNPATCHED=1  *     tools/stage1-kc/test_x1e_mmap_align.c -o /tmp/test_x1e_mmap_align_unpatched && /tmp/test_x1e_mmap_align_unpatched
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GIB(n) ((uint64_t)(n) << 30)
#define MIB(n) ((uint64_t)(n) << 20)
#define KIB(n) ((uint64_t)(n) << 10)

#define VA_MIN          KIB(4)
#define VA_MAX          GIB(448) /* 0x70_0000_0000: BCM2837 39-bit user VA */
#define PAGE_4K         KIB(4)
#define MASK_16K        ((uint64_t)0x3fff) /* 0027 vm_map_locate_space_anywhere floor */

#define MAP_FIXED       0x0010
#define MAP_ANON        0x1000
#define VM_PROT_NONE    0
#define VM_PROT_READ    1
#define VM_PROT_WRITE   2
#define VM_PROT_EXEC    4

#define KERN_SUCCESS    0
#define KERN_NO_SPACE   3

#define X1E_MMAP_LARGE_ALIGN_MIN (1ULL << 28) /* 256 MiB */
#define X1E_MMAP_LARGE_ALIGN_MAX (1ULL << 37) /* 128 GiB */

typedef uint64_t mach_vm_offset_t;
typedef uint64_t vm_map_offset_t;
typedef uint64_t vm_map_size_t;

typedef struct {
    uint64_t start;
    uint64_t end;
} vme_t;

typedef struct {
    vme_t entries[128];
    size_t count;
    int call_count;
    uint64_t call_masks[32];
    uint64_t call_hints[32];
} mock_vm_map_t;

static int x1e_mmap_large_align = 1;
static uint32_t x1e_mmap_large_align_hits = 0;

static int
cmp_vme(const void *a, const void *b)
{
    const vme_t *ea = (const vme_t *)a;
    const vme_t *eb = (const vme_t *)b;
    if (ea->start < eb->start) return -1;
    if (ea->start > eb->start) return 1;
    return 0;
}

static void
map_reset(mock_vm_map_t *m)
{
    memset(m, 0, sizeof(*m));
}

static void
map_occupy(mock_vm_map_t *m, uint64_t start, uint64_t size)
{
    assert(m->count < 128);
    assert(start < VA_MAX && start + size <= VA_MAX && size > 0);
    m->entries[m->count].start = start;
    m->entries[m->count].end = start + size;
    m->count++;
    qsort(m->entries, m->count, sizeof(vme_t), cmp_vme);
}

static void
map_unmap(mock_vm_map_t *m, uint64_t start, uint64_t size)
{
    for (size_t i = 0; i < m->count; i++) {
        if (m->entries[i].start == start && m->entries[i].end == start + size) {
            memmove(&m->entries[i], &m->entries[i + 1], (m->count - i - 1) * sizeof(vme_t));
            m->count--;
            return;
        }
    }
    assert(!"map_unmap target not found");
}

static void
map_seed_typical_macos_process(mock_vm_map_t *m)
{
    map_reset(m);
    /* __PAGEZERO [0, 4 GiB) */
    map_occupy(m, 0, GIB(4));
    /* Executable + dyld + stacks + malloc zones [4 GiB, 6 GiB) */
    map_occupy(m, GIB(4), GIB(2));
    /* dyld shared cache region [6 GiB, 14 GiB) */
    map_occupy(m, GIB(6), GIB(8));
}

static uint64_t
align_up(uint64_t v, uint64_t mask)
{
    if (v > UINT64_MAX - mask) return UINT64_MAX;
    return (v + mask) & ~mask;
}

/*
 * Faithful model of vm_map_locate_space_anywhere() with 0027's 16 KiB floor
 * (`mask |= 0x3fff` for 64-bit non-32bit-VA user maps).
 */
static int
mock_mach_vm_map_kernel(mock_vm_map_t *m, vm_map_offset_t *user_addr,
    vm_map_size_t user_size, mach_vm_offset_t mask,
    bool is_fixed, bool is_32bit_va, bool is_64bit_proc)
{
    if (m->call_count < 32) {
        m->call_masks[m->call_count] = mask;
        m->call_hints[m->call_count] = *user_addr;
    }
    m->call_count++;

    if (user_size == 0 || user_size > VA_MAX - VA_MIN) {
        return KERN_NO_SPACE;
    }

    if (is_fixed) {
        uint64_t s = *user_addr;
        if (s < VA_MIN || s > VA_MAX || user_size > VA_MAX - s) {
            return KERN_NO_SPACE;
        }
        uint64_t e = s + user_size;
        for (size_t i = 0; i < m->count; i++) {
            if (s < m->entries[i].end && e > m->entries[i].start) {
                return KERN_NO_SPACE;
            }
        }
        map_occupy(m, s, user_size);
        return KERN_SUCCESS;
    }

    uint64_t min_addr = *user_addr;
    if (min_addr < VA_MIN) min_addr = VA_MIN;
    if (min_addr >= VA_MAX || VA_MAX - min_addr < user_size) {
        return KERN_NO_SPACE;
    }

    /* 0027-x1e-user-16k-va-alignment.patch floor in vm_map_locate_space_anywhere */
    uint64_t eff_mask = mask | (PAGE_4K - 1);
    if (is_64bit_proc && !is_32bit_va) {
        eff_mask |= MASK_16K;
    }

    uint64_t cursor = min_addr;
    for (size_t i = 0; i <= m->count; i++) {
        uint64_t hole_start = (i == 0) ? VA_MIN : m->entries[i - 1].end;
        uint64_t hole_end = (i == m->count) ? VA_MAX : m->entries[i].start;
        if (hole_end <= cursor) continue;
        uint64_t lo = (hole_start > cursor) ? hole_start : cursor;
        uint64_t cand = align_up(lo, eff_mask);
        if (cand < hole_end && user_size <= hole_end - cand) {
            map_occupy(m, cand, user_size);
            *user_addr = cand;
            return KERN_SUCCESS;
        }
        if (i < m->count && m->entries[i].end > cursor) {
            cursor = m->entries[i].end;
        }
    }
    return KERN_NO_SPACE;
}

/* Exact anonymous-mmap logic from 0047-x1e-large-anon-mmap-natural-align.patch */
static int
sim_mmap_anon(mock_vm_map_t *user_map, vm_map_offset_t *addr_inout,
    vm_map_size_t user_size, int prot, int flags,
    bool is_32bit_va, bool is_64bit_proc)
{
    vm_map_offset_t user_addr = *addr_inout;
    int num_retries = 0;
    int result;

    const mach_vm_offset_t anywhere_mask = (flags & MAP_FIXED) ? 0 : MASK_16K;
    user_map->call_count = 0;

#ifndef X1E_MMAP_ALIGN_UNPATCHED
    mach_vm_offset_t align_mask = anywhere_mask;
    const vm_map_offset_t orig_user_addr = user_addr;
    if (x1e_mmap_large_align != 0 &&
        (flags & MAP_FIXED) == 0 &&
        !is_32bit_va &&
        prot == VM_PROT_NONE &&
        is_64bit_proc &&
        user_size >= X1E_MMAP_LARGE_ALIGN_MIN) {
        uint64_t lsb = (uint64_t)user_size & (~(uint64_t)user_size + 1ULL);
        if (lsb >= X1E_MMAP_LARGE_ALIGN_MIN) {
            if (lsb > X1E_MMAP_LARGE_ALIGN_MAX) {
                lsb = X1E_MMAP_LARGE_ALIGN_MAX;
            }
            if ((lsb - 1ULL) > (uint64_t)align_mask) {
                align_mask = (mach_vm_offset_t)(lsb - 1ULL);
            }
        }
    }
#else
    (void)prot;
    const mach_vm_offset_t align_mask = anywhere_mask;
#endif

map_anon_retry:
    result = mock_mach_vm_map_kernel(user_map, &user_addr, user_size,
        align_mask, (flags & MAP_FIXED) != 0, is_32bit_va, is_64bit_proc);

    if ((result == KERN_NO_SPACE) && ((flags & MAP_FIXED) == 0) && user_addr && (num_retries++ == 0)) {
        user_addr = PAGE_4K;
        goto map_anon_retry;
    }
#ifndef X1E_MMAP_ALIGN_UNPATCHED
    if ((result == KERN_NO_SPACE) && ((flags & MAP_FIXED) == 0) && (align_mask > anywhere_mask)) {
        uint64_t next_align = ((uint64_t)align_mask + 1ULL) >> 1;
        if (next_align >= X1E_MMAP_LARGE_ALIGN_MIN &&
            (next_align - 1ULL) > (uint64_t)anywhere_mask) {
            align_mask = (mach_vm_offset_t)(next_align - 1ULL);
            user_addr = PAGE_4K;
            num_retries = 1;
        } else {
            align_mask = anywhere_mask;
            user_addr = orig_user_addr;
            num_retries = 0;
        }
        goto map_anon_retry;
    }
    if (result == KERN_SUCCESS && align_mask > anywhere_mask) {
        __atomic_fetch_add(&x1e_mmap_large_align_hits, 1u, __ATOMIC_RELAXED);
    }
#endif

    if (result == KERN_SUCCESS) {
        *addr_inout = user_addr;
    }
    return result;
}

static bool
test_chromium_electron_oilpan_sequence(void)
{
    mock_vm_map_t m;
    map_seed_typical_macos_process(&m);
    x1e_mmap_large_align = 1;
    uint32_t hits_before = x1e_mmap_large_align_hits;

    /*
     * Exact Chromium/Electron/V8/PartitionAlloc/Oilpan sequence observed in
     * MAS-signed Electron apps (e.g. Douyin) with >1 TiB random hints:
     * 16G + 16G + 128G + 32G + 4G + 32G (Oilpan CagedHeap).
     */
    uint64_t sizes[] = { GIB(16), GIB(16), GIB(128), GIB(32), GIB(4), GIB(32) };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        uint64_t addr = 0x0000110000000000ULL + (i * GIB(64));
        int kr = sim_mmap_anon(&m, &addr, sizes[i], VM_PROT_NONE, MAP_ANON, false, true);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "[FAIL] T1 step %zu (%llu GiB): KERN_NO_SPACE\n",
                i, (unsigned long long)(sizes[i] >> 30));
            return false;
        }
        if ((addr & (sizes[i] - 1)) != 0) {
            fprintf(stderr, "[FAIL] T1 step %zu (%llu GiB): unaligned addr=0x%llx "
                "(requires %llu GiB alignment; forces 2x over-allocation on 39-bit VA)\n",
                i, (unsigned long long)(sizes[i] >> 30),
                (unsigned long long)addr, (unsigned long long)(sizes[i] >> 30));
            return false;
        }
        assert(addr + sizes[i] <= VA_MAX);
        assert(m.call_count <= 2);
    }
    assert(x1e_mmap_large_align_hits == hits_before + 6);

    /* Also verify caller never needs 2x over-allocation (64G - 4K) even when VA is half full */
    uint64_t caddr = 0x0000180000000000ULL;
    int kr2 = sim_mmap_anon(&m, &caddr, GIB(32), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr2 == KERN_SUCCESS && (caddr & (GIB(32) - 1)) == 0);
    map_unmap(&m, caddr, GIB(32));

    printf("[PASS] T1 Chromium/Electron/Oilpan sequence (16G+16G+128G+32G+4G+32G, 1-shot natural align)\n");
    return true;
}

static void
test_power_of_two_sweep(void)
{
    x1e_mmap_large_align = 1;
    uint64_t sizes[] = {
        MIB(256), MIB(512), GIB(1), GIB(2), GIB(4), GIB(8),
        GIB(16), GIB(32), GIB(64), GIB(128)
    };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        mock_vm_map_t m;
        map_seed_typical_macos_process(&m);
        uint64_t addr = 0x0000220000000000ULL;
        int kr = sim_mmap_anon(&m, &addr, sizes[i], VM_PROT_NONE, MAP_ANON, false, true);
        assert(kr == KERN_SUCCESS);
        assert((addr & (sizes[i] - 1)) == 0);
        assert(m.call_count <= 2);
    }
    printf("[PASS] T2 Power-of-two sweep (256M..128G)\n");
}

static void
test_guard_padded_and_oversized(void)
{
    x1e_mmap_large_align = 1;
    struct {
        uint64_t size;
        uint64_t expected_align;
    } cases[] = {
        { GIB(96),  GIB(32)  }, /* 64G + 32G */
        { GIB(160), GIB(32)  }, /* 128G + 32G */
        { GIB(48),  GIB(16)  }, /* 32G + 16G */
        { GIB(10),  GIB(2)   }, /* Wasm 10G guard */
        { MIB(768), MIB(256) }, /* 512M + 256M */
        { GIB(256), GIB(128) }, /* Capped at 128G */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mock_vm_map_t m;
        map_seed_typical_macos_process(&m);
        uint64_t addr = 0x0000330000000000ULL;
        int kr = sim_mmap_anon(&m, &addr, cases[i].size, VM_PROT_NONE, MAP_ANON, false, true);
        assert(kr == KERN_SUCCESS);
        assert((addr & (cases[i].expected_align - 1)) == 0);
        assert(addr + cases[i].size <= VA_MAX);
    }
    printf("[PASS] T3 Guard-padded multiples (96G/160G/48G/10G/768M) & 256G cap\n");
}

static void
test_impossible_oversize_termination(void)
{
    mock_vm_map_t m;
    map_seed_typical_macos_process(&m);
    x1e_mmap_large_align = 1;
    uint32_t hits_before = x1e_mmap_large_align_hits;

    uint64_t addr = 0x0000100000000000ULL;
    int kr = sim_mmap_anon(&m, &addr, GIB(512), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_NO_SPACE);
    assert(m.call_count == 13); /* 2 at 128G + 9 halved (64G..256M) + 2 at stock mask=0 */
    assert(m.call_masks[0] == GIB(128) - 1);
    assert(m.call_masks[11] == MASK_16K);
    assert(m.call_masks[12] == MASK_16K);
    assert(x1e_mmap_large_align_hits == hits_before);

    /* With NULL hint: no duplicate retry on halved masks or final stock pass */
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, GIB(1024), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_NO_SPACE);
    assert(m.call_count == 11); /* 1 at 128G + 9 halved + 1 at stock mask=0 */
    assert(m.call_masks[10] == MASK_16K);
    assert(m.call_hints[10] == 0);
    printf("[PASS] T4 Impossible sizes (512G/1T) bounded termination (<=13 calls, 0 dupes)\n");
}

static void
test_fragmentation_halving_and_stock_16k_floor(void)
{
    x1e_mmap_large_align = 1;

    /* Case A: Block every 32 GiB boundary so no 32G-aligned 32G hole exists,
     * leaving [48 GiB, 80 GiB) free (16G-aligned, 32 GiB wide). */
    mock_vm_map_t m;
    map_reset(&m);
    for (uint64_t b = 0; b < VA_MAX; b += GIB(32)) {
        if (b == GIB(64)) {
            map_occupy(&m, GIB(80), KIB(16));
            continue;
        }
        map_occupy(&m, b, KIB(16));
    }
    uint64_t addr = 0x0000100000000000ULL;
    int kr = sim_mmap_anon(&m, &addr, GIB(32), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS);
    assert(addr == GIB(48)); /* Halved 32G -> 16G */
    assert((addr & (GIB(16) - 1)) == 0);

    /* Case B: Only an unaligned 32 GiB hole [48 GiB + 16 KiB, 80 GiB + 16 KiB) exists.
     * Must fall all the way down to mask=0 (preserving 0027's 16 KiB floor) and SUCCEED. */
    map_reset(&m);
    map_occupy(&m, 0, GIB(48) + KIB(16));
    map_occupy(&m, GIB(80) + KIB(16), VA_MAX - (GIB(80) + KIB(16)));
    uint32_t hits_before = x1e_mmap_large_align_hits;
    addr = GIB(48) + KIB(16);
    kr = sim_mmap_anon(&m, &addr, GIB(32), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS);
    assert(addr == GIB(48) + KIB(16));
    assert((addr & MASK_16K) == 0);
    assert(x1e_mmap_large_align_hits == hits_before);
    assert(m.call_masks[m.call_count - 1] == MASK_16K);
    assert(m.call_hints[m.call_count - 1] == GIB(48) + KIB(16));
    printf("[PASS] T5 Fragmented VA halving (32G->16G) & stock 16K fallback (0 false ENOMEM)\n");
}

static void
test_exclusions_and_killswitch(void)
{
    mock_vm_map_t m;
    x1e_mmap_large_align = 1;
    uint32_t hits_before = x1e_mmap_large_align_hits;

    /* 1. MAP_FIXED untouched */
    map_seed_typical_macos_process(&m);
    uint64_t addr = GIB(20) + KIB(4);
    int kr = sim_mmap_anon(&m, &addr, GIB(32), VM_PROT_NONE, MAP_ANON | MAP_FIXED, false, true);
    assert(kr == KERN_SUCCESS && addr == GIB(20) + KIB(4));
    assert(m.call_count == 1 && m.call_masks[0] == 0);

    /* 2. PROT_READ|PROT_WRITE untouched */
    map_seed_typical_macos_process(&m);
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, GIB(1), VM_PROT_READ | VM_PROT_WRITE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS && m.call_count == 1 && m.call_masks[0] == MASK_16K);
    assert((addr & MASK_16K) == 0); /* 0027 16K floor still enforced */

    /* 3. Size < 256 MiB untouched */
    map_seed_typical_macos_process(&m);
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, MIB(128), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS && m.call_count == 1 && m.call_masks[0] == MASK_16K);

    /* 4. Unaligned size (256 MiB + 16 KiB -> lsb = 16 KiB) untouched */
    map_seed_typical_macos_process(&m);
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, MIB(256) + KIB(16), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS && m.call_count == 1 && m.call_masks[0] == MASK_16K);

    /* 5. MAP_32BIT / 32-bit process untouched */
    map_seed_typical_macos_process(&m);
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, GIB(1), VM_PROT_NONE, MAP_ANON, true, true);
    assert(kr == KERN_SUCCESS && m.call_count == 1 && m.call_masks[0] == MASK_16K);

    map_seed_typical_macos_process(&m);
    addr = 0;
    kr = sim_mmap_anon(&m, &addr, GIB(1), VM_PROT_NONE, MAP_ANON, false, false);
    assert(kr == KERN_SUCCESS && m.call_count == 1 && m.call_masks[0] == MASK_16K);

    /* 6. Kill-switch debug.x1e_mmap_large_align = 0 reverts immediately to stock behavior */
    x1e_mmap_large_align = 0;
    map_seed_typical_macos_process(&m);
    addr = 0x0000100000000000ULL;
    kr = sim_mmap_anon(&m, &addr, GIB(32), VM_PROT_NONE, MAP_ANON, false, true);
    assert(kr == KERN_SUCCESS && addr == GIB(14)); /* Unaligned 14 GiB, exact stock behavior */
    assert(m.call_count == 2 && m.call_masks[0] == MASK_16K && m.call_masks[1] == MASK_16K);

    assert(x1e_mmap_large_align_hits == hits_before);
    x1e_mmap_large_align = 1;
    printf("[PASS] T6 Exclusions (MAP_FIXED/RW/<256M/non-pow2/32bit) & kill-switch=0\n");
}

int
main(void)
{
    if (!test_chromium_electron_oilpan_sequence()) {
        fprintf(stderr, "FAILED: large PROT_NONE anonymous mmap lacked natural alignment!\n");
        return 1;
    }
    test_power_of_two_sweep();
    test_guard_padded_and_oversized();
    test_impossible_oversize_termination();
    test_fragmentation_halving_and_stock_16k_floor();
    test_exclusions_and_killswitch();
    printf("ALL X1E 0047 MMAP ALIGNMENT HOST TESTS PASSED!\n");
    return 0;
}
