/* Host unit tests for main/ct_prov_frag.c. Run by tools/run_host_tests.py. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ct_prov_frag.h"

static int checks, fails;

static void expect(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static void fill_pattern(char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        buf[i] = (char)('A' + (i % 26));
    }
    buf[n] = '\0';
}

static void test_roundtrip_mtus(void)
{
    static const int mtus[] = { 23, 64, 185, 247, 512 };
    char payload[3200];
    fill_pattern(payload, 2500);

    for (size_t m = 0; m < sizeof(mtus) / sizeof(mtus[0]); m++) {
        int mtu = mtus[m];
        int count = ct_frag_frame_count(mtu, 2500);
        expect(count > 0 && count <= 255, "frame count valid for 2500B");
        if (mtu == 23) {
            /* 15 B payload/frame -> 167 frames (> old 64-frame cap!) */
            expect(count == 167, "MTU 23 2500B uses 167 frames");
        }

        ct_frag_assembler_t rx;
        ct_frag_assembler_init(&rx, mtu);
        uint8_t fbuf[520];
        ct_frag_feed_t st = CT_FRAG_ASSEMBLING;
        for (int i = 0; i < count; i++) {
            int flen = ct_frag_build_frame(mtu, CT_FRAG_KIND_REQUEST, 42,
                                           payload, 2500, i, count, fbuf, sizeof(fbuf));
            expect(flen > CT_FRAG_HDR_SIZE, "build_frame positive len");
            st = ct_frag_feed(&rx, fbuf, (size_t)flen);
            if (i < count - 1) {
                expect(st == CT_FRAG_ASSEMBLING, "intermediate assembling");
            }
        }
        expect(st == CT_FRAG_ASSEMBLED, "final assembled");
        expect(rx.packet.kind == CT_FRAG_KIND_REQUEST, "kind matches");
        expect(rx.packet.message_id == 42, "mid matches");
        expect(rx.packet.len == 2500, "len matches");
        expect(rx.packet.bytes && memcmp(rx.packet.bytes, payload, 2500) == 0, "payload matches");
        free(rx.packet.bytes);
        ct_frag_assembler_deinit(&rx);
    }
}

static void test_slice_compat(void)
{
    char payload[512];
    fill_pattern(payload, 400);
    uint8_t *frames[64] = {0};
    size_t lens[64] = {0};
    int n = ct_frag_slice(23, CT_FRAG_KIND_RESPONSE, 7, payload, 400, frames, lens, 64);
    expect(n == 27, "ct_frag_slice 400B @ MTU 23 -> 27 frames");

    ct_frag_assembler_t rx;
    ct_frag_assembler_init(&rx, 23);
    ct_frag_feed_t st = CT_FRAG_ASSEMBLING;
    for (int i = 0; i < n; i++) {
        st = ct_frag_feed(&rx, frames[i], lens[i]);
        free(frames[i]);
    }
    expect(st == CT_FRAG_ASSEMBLED && rx.packet.len == 400 &&
           memcmp(rx.packet.bytes, payload, 400) == 0,
           "ct_frag_slice roundtrip");
    free(rx.packet.bytes);
    ct_frag_assembler_deinit(&rx);
}

static void test_rejections(void)
{
    ct_frag_assembler_t rx;
    ct_frag_assembler_init(&rx, 23);

    /* Bad magic */
    uint8_t bad_magic[] = { 0x00, CT_FRAG_KIND_REQUEST, 1, 0, 1, 'a' };
    expect(ct_frag_feed(&rx, bad_magic, sizeof(bad_magic)) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "bad_magic") == 0, "bad magic rejected");

    /* Empty single-frame payload */
    uint8_t empty[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 1, 0, 1 };
    expect(ct_frag_feed(&rx, empty, sizeof(empty)) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "empty_payload") == 0, "empty payload rejected");

    /* Out of order start (index != 0) */
    uint8_t ooo[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 1, 1, 2, 'a' };
    expect(ct_frag_feed(&rx, ooo, sizeof(ooo)) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "out_of_order") == 0, "index!=0 start rejected");

    /* Duplicate fragment */
    uint8_t f0[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 2, 0, 2, 'a' };
    expect(ct_frag_feed(&rx, f0, sizeof(f0)) == CT_FRAG_ASSEMBLING, "frag 0 accepted");
    expect(ct_frag_feed(&rx, f0, sizeof(f0)) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "duplicate_fragment") == 0, "duplicate rejected");

    /* Header changed mid-stream */
    expect(ct_frag_feed(&rx, f0, sizeof(f0)) == CT_FRAG_ASSEMBLING, "frag 0 again");
    uint8_t f1_diff[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 9, 1, 2, 'b' };
    expect(ct_frag_feed(&rx, f1_diff, sizeof(f1_diff)) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "header_changed") == 0, "header change rejected");

    /* Oversized size_t wrap attempt (len = SIZE_MAX) */
    uint8_t f_huge[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 3, 0, 2, 'x' };
    uint8_t f_huge1[] = { CT_FRAG_MAGIC, CT_FRAG_KIND_REQUEST, 3, 1, 2, 'y' };
    expect(ct_frag_feed(&rx, f_huge, sizeof(f_huge)) == CT_FRAG_ASSEMBLING, "frag 0 for wrap");
    expect(ct_frag_feed(&rx, f_huge1, (size_t)-1) == CT_FRAG_REJECTED &&
           strcmp(rx.reject_reason, "oversized") == 0, "size_t wrap rejected");

    /* Too many frames (> 255) for MTU 23 */
    expect(ct_frag_frame_count(23, 4096) == -1, "4096B @ MTU 23 exceeds 255 frames");
    expect(ct_frag_frame_count(247, 4096) > 0, "4096B @ MTU 247 fits");

    ct_frag_assembler_deinit(&rx);
}

int main(void)
{
    test_roundtrip_mtus();
    test_slice_compat();
    test_rejections();
    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}
