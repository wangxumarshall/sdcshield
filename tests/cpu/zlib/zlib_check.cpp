/**
 * @file
 *
 * @copyright
 * Copyright 2026.
 * SPDX-License-Identifier: Apache-2.0
 *
 * @test @b zlib_check
 * @parblock
 * zlib level-1 deflate stream byte-for-byte golden SDC check over a
 * synthetic identifier-text payload. Ported from the field reproduction
 * script in the CPU 142 SDC diagnosis (dslog/): a pinned single core
 * re-compresses the SAME ~850 KiB identifier text (512-token vocabulary of
 * "ident_%04x_%05x" tokens, 50000 space-joined tokens = 849999 bytes) at
 * level 1 and compares every compressed stream against a reference stream
 * computed once. The field script measured ~1682 rounds / 10 s with an
 * ~11.4% per-round corruption rate on the faulty core; the identifier-text
 * structure is what makes the byte-granular deflate output writes hit the
 * defect (a CANN-header payload only reached 0.81%/round).
 *
 * Differences from the field script, all in favour of detection rate:
 *  - payload comes from the framework RNG (random32(), -s replayable), not
 *    a Python MT19937 sequence; same vocabulary size / token length /
 *    repetition structure, so the LZ77 match density and output write
 *    pattern are isomorphic;
 *  - one z_stream per worker, reused via deflateReset() (zlib documents it
 *    as equivalent to deflateEnd+deflateInit without reallocating state;
 *    init self-checks that the reset path reproduces the fresh-init golden
 *    byte-for-byte). This removes the per-round ~260 KiB state alloc/free
 *    and Python object churn, so more rounds fit the window;
 *  - thread-local output buffer reused across rounds;
 *  - default 10 s window (desired_duration) with fracturing disabled, so a
 *    single continuous run maximizes rounds (the T5 lesson: auto-fracture
 *    would slice the window into thousands of tiny fragments).
 *
 * Compression parameters mirror Python zlib.compress(data, 1): zlib
 * wrapper (windowBits 15, NOT the gzip 15+16 of the legacy zlib tests),
 * memLevel 8, Z_DEFAULT_STRATEGY, level 1. Golden is computed once in init
 * and verified two ways before any worker runs: the deflateReset-reused
 * stream must reproduce it, and inflate(golden) must restore the input
 * exactly. A failure of either self-check is itself SDC evidence and fails
 * loudly (never SKIP).
 *
 * On a stream mismatch the cold path reproduces the field script's
 * three-dimensional fingerprint (XOR histogram, flip direction 0->1/1->0/
 * mixed, byte-offset mod-8 histogram) in one log line, then hands off to
 * memcmp_or_fail for the framework's standard miscompare dump.
 *
 * Honest boundary: the golden is produced by the same libz deflate path
 * (same-source golden, diagnosis T3); a deterministic bias invisible to
 * the inflate round-trip is not detectable here, exactly as in the field
 * script. No knobs: level is fixed at 1 to mirror the field workload.
 * @endparblock
 */

#include <sandstone.h>

#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

constexpr size_t kVocabSize = 512;
constexpr size_t kTokens = 50000;
constexpr size_t kTokenLen = 16;   /* "ident_" + %04x + "_" + %05x */
constexpr size_t kInputSize = kTokens * kTokenLen + (kTokens - 1);
constexpr int kLevel = 1;

static_assert(kInputSize == 849999, "payload size must match the field script");
static_assert(kInputSize <= UINT_MAX, "zlib avail_in is uInt");

struct zlib_check_data {
    uint8_t *input;          /* read-only after init, shared by all workers */
    uint8_t *golden;         /* reference deflate stream, computed once in init */
    size_t golden_size;
    size_t out_cap;          /* compressBound(input) + margin */
};

} // unnamed namespace

/* Compress one full payload into out using an already-initialized stream.
 * deflateReset() restores the initial compression state (zlib: equivalent
 * to deflateEnd+deflateInit without reallocating), so the output is
 * byte-identical to a fresh deflateInit2 with the same parameters. Returns
 * Z_OK and writes *out_len on success, otherwise the zlib error code. */
static int zlib_check_compress(z_stream *s, const uint8_t *in, size_t in_len,
                               uint8_t *out, size_t out_cap, size_t *out_len)
{
    int rc = deflateReset(s);
    if (rc != Z_OK)
        return rc;
    s->next_in = const_cast<Bytef *>(in);
    s->avail_in = static_cast<uInt>(in_len);
    s->next_out = out;
    s->avail_out = static_cast<uInt>(out_cap);
    do {
        rc = deflate(s, Z_FINISH);
    } while (rc == Z_OK);
    if (rc != Z_STREAM_END)
        return rc;
    *out_len = static_cast<size_t>(s->total_out);
    return Z_OK;
}

[[gnu::cold, noreturn]]
static void zlib_check_fail_status(long round, int rc)
{
    report_fail_msg("zlib_check round %ld: deflate failed: %s (%d)",
                    round, zError(rc), rc);
}

/* Cold-path fingerprint over the (possibly unequal-length) streams, then
 * hand off to the framework. Mirrors the field script's xor / direction /
 * offset-mod-8 counters. One compact log line keeps within the per-thread
 * message budget; memcmp_or_fail adds the standard miscompare dump. */
[[gnu::cold, noreturn]]
static void zlib_check_fail_stream(long round, const uint8_t *actual, size_t actual_len,
                                   const uint8_t *expected, size_t expected_len)
{
    const size_t n = actual_len < expected_len ? actual_len : expected_len;
    size_t hist[256] = {};
    size_t mod8[8] = {};
    size_t up = 0, down = 0, mixed = 0;
    size_t up_bits = 0, down_bits = 0;
    size_t count = 0;
    ptrdiff_t first = -1;

    for (size_t i = 0; i < n; ++i) {
        const uint8_t x = actual[i] ^ expected[i];
        if (!x)
            continue;
        ++count;
        if (first < 0)
            first = static_cast<ptrdiff_t>(i);
        ++hist[x];
        ++mod8[i & 7];
        const unsigned u = actual[i] & x;
        const unsigned d = expected[i] & x;
        up_bits += __builtin_popcount(u);
        down_bits += __builtin_popcount(d);
        if (d == 0 && u == x)
            ++up;            /* every flipped bit went 0 -> 1 */
        else if (u == 0 && d == x)
            ++down;          /* every flipped bit went 1 -> 0 */
        else
            ++mixed;
    }

    char line[256];
    std::string s;
    int off = snprintf(line, sizeof(line),
                       "zlib_check round %ld: lengths %zu/%zu, %zu differing bytes",
                       round, actual_len, expected_len, count);
    s.assign(line, off);
    if (count) {
        off = snprintf(line, sizeof(line), ", first @%td (off%%8=%td)",
                       first, first & 7);
        s.append(line, off);
    } else {
        s += ", prefix identical (length-only mismatch)";
    }

    s += " xor[";
    size_t shown = 0, buckets = 0;
    for (int v = 1; v < 256; ++v) {
        if (!hist[v])
            continue;
        ++buckets;
        if (shown < 16) {
            off = snprintf(line, sizeof(line), "%s0x%02x:%zu",
                           shown ? " " : "", v, hist[v]);
            s.append(line, off);
            ++shown;
        }
    }
    if (buckets > shown) {
        off = snprintf(line, sizeof(line), " +%zu more", buckets - shown);
        s.append(line, off);
    }
    s += "]";

    off = snprintf(line, sizeof(line),
                   " dir{0->1:%zu 1->0:%zu mixed:%zu bits+%zu/-%zu}",
                   up, down, mixed, up_bits, down_bits);
    s.append(line, off);

    s += " off%8[";
    for (int i = 0; i < 8; ++i) {
        off = snprintf(line, sizeof(line), "%s%zu", i ? "," : "", mod8[i]);
        s.append(line, off);
    }
    s += "]";

    log_error("%s", s.c_str());

    if (actual_len == expected_len)
        memcmp_or_fail(actual, expected, expected_len);
    report_fail_msg("zlib_check round %ld: compressed length %zu != golden %zu",
                    round, actual_len, expected_len);
}

static int zlib_check_init(struct test *test)
{
    auto d = new zlib_check_data;
    d->out_cap = static_cast<size_t>(compressBound(kInputSize)) + 64;
    d->input = static_cast<uint8_t *>(malloc(kInputSize));
    d->golden = static_cast<uint8_t *>(malloc(d->out_cap));
    if (!d->input || !d->golden)
        report_fail_msg("zlib_check init: OOM (%zu + %zu bytes)",
                        kInputSize, d->out_cap);

    /* Framework RNG only (random32): vocabulary suffixes and token draws.
     * Isomorphic to the field script's payload structure; -s replayable. */
    char vocab[kVocabSize][kTokenLen + 1];
    for (size_t i = 0; i < kVocabSize; ++i) {
        const unsigned suffix = random32() % (1u << 20);
        snprintf(vocab[i], sizeof(vocab[i]), "ident_%04x_%05x",
                 static_cast<unsigned>(i), suffix);
    }
    uint8_t *p = d->input;
    for (size_t j = 0; j < kTokens; ++j) {
        const unsigned idx = random32() & (kVocabSize - 1);
        memcpy(p, vocab[idx], kTokenLen);
        p += kTokenLen;
        if (j + 1 != kTokens)
            *p++ = ' ';
    }

    /* Golden: one fresh-init compression (zlib wrapper, windowBits 15,
     * memLevel 8, default strategy — mirrors Python zlib.compress(data,1)). */
    z_stream s;
    memset(&s, 0, sizeof(s));
    int rc = deflateInit2(&s, kLevel, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
    if (rc != Z_OK)
        report_fail_msg("zlib_check init: deflateInit2 failed: %s (%d)",
                        zError(rc), rc);
    size_t gsize = 0;
    rc = zlib_check_compress(&s, d->input, kInputSize, d->golden, d->out_cap, &gsize);
    deflateEnd(&s);
    if (rc != Z_OK)
        report_fail_msg("zlib_check init: golden deflate failed: %s (%d)",
                        zError(rc), rc);
    d->golden_size = gsize;

    /* Self-check 1: the deflateReset-reused path (what workers use) must
     * reproduce the fresh-init golden byte-for-byte. */
    uint8_t *tmp = static_cast<uint8_t *>(malloc(d->out_cap));
    if (!tmp)
        report_fail_msg("zlib_check init: OOM self-check buffer (%zu bytes)", d->out_cap);
    z_stream rs;
    memset(&rs, 0, sizeof(rs));
    rc = deflateInit2(&rs, kLevel, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
    if (rc != Z_OK)
        report_fail_msg("zlib_check init: self-check deflateInit2 failed: %s (%d)",
                        zError(rc), rc);
    size_t n = 0;
    rc = zlib_check_compress(&rs, d->input, kInputSize, tmp, d->out_cap, &n);
    deflateEnd(&rs);
    if (rc != Z_OK || n != gsize || memcmp(tmp, d->golden, gsize) != 0)
        report_fail_msg("zlib_check init: deflateReset path differs from fresh init "
                        "(rc=%d len=%zu golden=%zu)", rc, n, gsize);
    free(tmp);

    /* Self-check 2: inflate(golden) must restore the input exactly. A
     * failure here means the golden itself was corrupted (or libz is
     * broken) — that is SDC evidence, fail loudly, never SKIP. */
    uint8_t *verify = static_cast<uint8_t *>(malloc(kInputSize));
    if (!verify)
        report_fail_msg("zlib_check init: OOM verify buffer (%zu bytes)", kInputSize);
    z_stream inf;
    memset(&inf, 0, sizeof(inf));
    rc = inflateInit2(&inf, 15);
    if (rc != Z_OK)
        report_fail_msg("zlib_check init: inflateInit2 failed: %s (%d)",
                        zError(rc), rc);
    inf.next_in = d->golden;
    inf.avail_in = static_cast<uInt>(gsize);
    inf.next_out = verify;
    inf.avail_out = static_cast<uInt>(kInputSize);
    do {
        rc = inflate(&inf, Z_FINISH);
    } while (rc == Z_OK);
    const size_t vlen = static_cast<size_t>(inf.total_out);
    inflateEnd(&inf);
    if (rc != Z_STREAM_END || vlen != kInputSize ||
        memcmp(verify, d->input, kInputSize) != 0)
        report_fail_msg("zlib_check init: golden inflate self-check failed "
                        "(rc=%d len=%zu)", rc, vlen);
    free(verify);

    test->data = d;
    return EXIT_SUCCESS;
}

/* Per-worker reusable compression state and output buffer. test->data is
 * shared read-only; everything written during run must be thread-local
 * (isal_igzip precedent). Allocated lazily, intentionally not freed in
 * cleanup: the forked child exits right after and the OS reclaims it. */
static thread_local z_stream tls_stream;
static thread_local bool tls_stream_ready = false;
static thread_local uint8_t *tls_out = nullptr;

static int zlib_check_run(struct test *test, int)
{
    auto d = static_cast<zlib_check_data *>(test->data);

    if (__builtin_expect(!tls_stream_ready, 0)) {
        memset(&tls_stream, 0, sizeof(tls_stream));
        const int rc = deflateInit2(&tls_stream, kLevel, Z_DEFLATED, 15, 8,
                                    Z_DEFAULT_STRATEGY);
        if (rc != Z_OK)
            report_fail_msg("zlib_check run: deflateInit2 failed: %s (%d)",
                            zError(rc), rc);
        tls_stream_ready = true;
    }
    if (__builtin_expect(!tls_out, 0)) {
        tls_out = static_cast<uint8_t *>(malloc(d->out_cap));
        if (!tls_out)
            report_fail_msg("zlib_check: OOM thread output buffer (%zu bytes)",
                            d->out_cap);
    }

    long round = 0;
    TEST_LOOP(test, 1) {
        ++round;
        size_t n = 0;
        const int rc = zlib_check_compress(&tls_stream, d->input, kInputSize,
                                           tls_out, d->out_cap, &n);
        if (__builtin_expect(rc != Z_OK, 0))
            zlib_check_fail_status(round, rc);
        if (__builtin_expect(n != d->golden_size, 0))
            zlib_check_fail_stream(round, tls_out, n, d->golden, d->golden_size);
        if (__builtin_expect(memcmp(tls_out, d->golden, n) != 0, 0))
            zlib_check_fail_stream(round, tls_out, n, d->golden, d->golden_size);
    }
    return EXIT_SUCCESS;
}

static int zlib_check_cleanup(struct test *test)
{
    auto d = static_cast<zlib_check_data *>(test->data);
    free(d->input);
    free(d->golden);
    delete d;
    test->data = nullptr;
    return EXIT_SUCCESS;
}

DECLARE_TEST(zlib_check, "zlib level-1 deflate stream byte-for-byte golden SDC check (synthetic identifier text, 10 s default)")
    .groups = DECLARE_TEST_GROUPS(&group_compression),
    .test_init = zlib_check_init,
    .test_run = zlib_check_run,
    .test_cleanup = zlib_check_cleanup,
    .desired_duration = 10000,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_PROD,
END_DECLARE_TEST
