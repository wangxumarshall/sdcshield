/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b trampoline_flood
 * @parblock
 * Exception-trampoline flood (0203_test family, variant V12 —
 * 2026-12-04).
 *
 * Sequence 4 of the panic-reverse profile: the user-mode fault
 * trampoline — el0_da (kernel fault entry) -> page handling ->
 * ret_to_user (return trampoline). Every time user code touches a
 * not-yet-present page the kernel walks the high wire: switching to
 * kernel stacks, walking the page tables, allocating/zeroing the
 * page, restoring the trap frame — the kernel itself carrying the
 * critical data with no bystander. The 10-30 panic died on exactly
 * this wire (lr=0/sp=0/stack overflow mid-trampoline).
 *
 * User-space cannot manufacture a REAL translation exception
 * without dying — but it CAN manufacture the TRAMPOLINE at flood
 * rate, signal-free: every fresh anonymous page's FIRST touch is a
 * genuine el0_da entry (a demand-paging fault, the kernel handles
 * it and ret_to_user resumes user code transparently). This battery
 * floods that path: every round mmaps a batch of PAGES pages,
 * writes fresh random goldens through the fault-in touch, flips the
 * protection twice (PROT_NONE and back — two more kernel walks per
 * page), then reads back through the house pin and byte-compares
 * against the write-time golden — the trampoline's own accounting
 * face: the data the kernel carried across the wire must come back
 * intact — then munmaps the batch (the next round's first touch
 * faults all over again).
 *
 * Safety discipline (README risk order): this file was verified
 * single-threaded FIRST, then all-core — the kernel-fault flood is
 * the family's highest-risk shape; a lesion episode while this
 * battery is on-core may take the machine down, which is exactly
 * the faithful-death boundary this family accepts (documented in
 * the profile: the machine's episodes almost never leave
 * survivors).
 *
 * Detection faces: trampoline read-back face (byte-exact vs golden,
 * ZERO / GARBAGE triage with the page index), rotating verified-ALU
 * face on the last page's read-back (#373 discipline), dead load at
 * round top, back-to-back double store. House pins only, C++
 * structure, random data, NEON cargo — the user's 2026-12-04
 * directives.
 *
 * Honest boundaries: each fault is a MINOR fault on a fresh
 * anonymous page (zero-fill then write) — the trampoline walked is
 * the demand-paging one, not a protection-fault one (touching
 * PROT_NONE pages would deliver a real SIGSEGV, not a trampoline —
 * the protection flips add kernel PTE walks, not faults); the
 * syscall/fault rate is bounded by the kernel (~1e5-1e6/s), orders
 * below the LSU batteries' instruction rates — this battery's axis
 * is PATH DEPTH, not instruction density. mmap/mprotect/munmap
 * failures abort the round with a message.
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t   PAGES = 8;            /* batch depth per round */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pin: single-LDR form pinned, register free */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

static inline uint64x2_t rot_op_vec(uint64x2_t a, uint64x2_t b, int phase) {
    switch (phase) {
        case 0: return vaddq_u64(a, b);
        case 1: return veorq_u64(a, b);
        case 2: return vandq_u64(a, b);
        default: return vorrq_u64(a, b);
    }
}
static inline uint64_t rot_op_scalar(uint64_t a, uint64_t b, int phase) {
    switch (phase) {
        case 0: return a + b;
        case 1: return a ^ b;
        case 2: return a & b;
        default: return a | b;
    }
}
} // namespace
#endif /* __aarch64__ */

static int trampoline_flood_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int trampoline_flood_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int trampoline_flood_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    const long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) {
        report_fail_msg("%s: sysconf(_SC_PAGESIZE) failed", test->id);
        return EXIT_FAILURE;
    }
    const size_t batch_bytes = (size_t)page_sz * PAGES;

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    size_t round = 0;
    /* Time-check granularity: this body is syscall-bound (mmap + 2x mprotect
     * + munmap + 8 demand-paging faults per round), and those kernel paths
     * serialise across threads (mmap_sem, TLB shootdown IPIs). Measured on
     * Kunpeng 920, 96 threads: ~0.74 ms/round, so the family's usual 1 << 16
     * made the first -t deadline check ~48 s away (issue: -t 5000 ran 48 s,
     * and under load past the 60 s external timeout). 1 << 10 keeps the check
     * interval ~0.75 s at full core (~20 ms single-threaded) while the check
     * itself costs ~100 ns per 1024 rounds. */
    TEST_LOOP(test, 1 << 10) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. mmap the round's batch — every page absent, every first
         *    touch below is a genuine el0_da demand-paging trampoline. */
        auto *pages = (uint8_t *)mmap(nullptr, batch_bytes,
                                      PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pages == MAP_FAILED) {
            report_fail_msg("%s: mmap of %zu bytes failed at round %zu",
                            test->id, batch_bytes, round);
            return EXIT_FAILURE;
        }

        /* 2. fresh random goldens, written through the fault-in touch —
         *    each store on a fresh page walks the trampoline once. */
        uint64_t golden[PAGES][2];
        for (size_t p = 0; p < PAGES; ++p) {
            golden[p][0] = random64();
            golden[p][1] = random64();
            memcpy(pages + p * page_sz, golden[p], 16);
        }

        /* 3. two protection flips per batch — kernel PTE walks (not faults;
         *    the flips add wire traffic without delivering a signal). */
        if (mprotect(pages, batch_bytes, PROT_NONE) != 0 ||
            mprotect(pages, batch_bytes, PROT_READ | PROT_WRITE) != 0) {
            report_fail_msg("%s: mprotect flip failed at round %zu", test->id, round);
            munmap(pages, batch_bytes);
            return EXIT_FAILURE;
        }

        /* 4. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 5. the trampoline's own accounting face: read back through the
         *    house pin — the data the kernel carried across the wire
         *    (fault-in, PROT_NONE flip, flip back) must be intact. */
        uint64x2_t got[PAGES];
        for (size_t p = 0; p < PAGES; ++p)
            got[p] = load_vec(pages + p * page_sz);

#ifdef INJ1    /* read-back zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ2    /* read-back replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[1], g, sizeof(g)); }
#endif

        for (size_t p = 0; p < PAGES; ++p) {
            uint64_t back[2];
            memcpy(back, &got[p], sizeof(back));
            if (back[0] != golden[p][0] || back[1] != golden[p][1]) {
                if (back[0] == 0 && back[1] == 0)
                    report_fail_msg("%s: trampoline read-back miscompare "
                                    "round=%zu page %zu/%d ZERO capture "
                                    "(page lost / zero-filled after the wire)",
                                    test->id, round, p, (int)PAGES);
                else
                    report_fail_msg("%s: trampoline read-back miscompare "
                                    "round=%zu page %zu/%d got=0x%016lx%016lx "
                                    "want=0x%016lx%016lx — GARBAGE (the data "
                                    "the kernel carried across the trampoline "
                                    "came back corrupted)",
                                    test->id, round, p, (int)PAGES,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[p][1],
                                    (unsigned long)golden[p][0]);
                munmap(pages, batch_bytes);
                return EXIT_FAILURE;
            }
        }

#ifdef INJ3    /* stage-1 passed; single bit flipped on the ALU-face input */
        got[PAGES - 1] = veorq_u64(got[PAGES - 1], vdupq_n_u64(1));
#endif

        /* 6. rotating verified-ALU face on the last page's read-back;
         *    results double-stored. */
        {
            uint64_t src2[2] = { random64(), random64() };
            const uint64_t g0 = rot_op_scalar(golden[PAGES - 1][0], src2[0], phase);
            const uint64_t g1 = rot_op_scalar(golden[PAGES - 1][1], src2[1], phase);
            const uint64x2_t t = rot_op_vec(got[PAGES - 1], load_vec(src2), phase);
            vst1q_u64(&temp[0], t);
            vst1q_u64(&results[0], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            if (lanes[0] != g0 || lanes[1] != g1) {
                report_fail_msg("%s: ROT-ALU miscompare round=%zu phase=%d "
                                "(read-backs all matched golden — corruption on "
                                "the integer ALU face) got=0x%016lx%016lx "
                                "want=0x%016lx%016lx",
                                test->id, round, phase,
                                (unsigned long)lanes[1], (unsigned long)lanes[0],
                                (unsigned long)g1, (unsigned long)g0);
                munmap(pages, batch_bytes);
                return EXIT_FAILURE;
            }
        }

        munmap(pages, batch_bytes);
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

DECLARE_TEST(trampoline_flood, "exception-trampoline flood (0203_test family variant V12): sequence 4 — the user-mode fault trampoline (el0_da -> page handling -> ret_to_user), the 10-30 panic's death wire — user space cannot manufacture a real translation exception without dying, but it CAN flood the trampoline signal-free: every fresh anonymous page's FIRST touch is a genuine el0_da demand-paging entry (the kernel handles it and resumes user code transparently); every round mmaps a PAGES=8 batch, writes fresh random goldens through the fault-in touches, flips the protection twice (PROT_NONE and back — kernel PTE walks, no signal), reads back through the house pin and byte-compares against the write-time golden (the trampoline's own accounting face: what the kernel carried across the wire must come back intact), then munmaps — the next round faults all over again; rotating verified-ALU face + dead load + back-to-back double store; house pins, random data, NEON cargo; honest boundaries: each fault is a MINOR fault on a fresh anonymous page (demand-paging trampoline, not a protection fault — touching PROT_NONE would deliver a real SIGSEGV); the syscall/fault rate is kernel-bounded (~1e5-1e6/s), orders below the LSU batteries' instruction rates — this battery's axis is PATH DEPTH, not instruction density; safety discipline: verified single-threaded first, then all-core; a lesion episode on-core may take the machine down — the faithful-death boundary this family accepts")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = trampoline_flood_init,
    .test_run = trampoline_flood_run,
    .test_cleanup = trampoline_flood_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
