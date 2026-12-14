/* SPDX-License-Identifier: GPL-3.0-only */
/* tools/blockcount's self-test driver (run.py --selftest): not instrumented. Prints FAIL lines and "selftest ok". */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
extern uint64_t __bc_cnt[];
extern const uint32_t __bc_nbb;
extern uint64_t bc_t1(uint64_t n);
extern uint32_t bc_t2(const uint32_t *a, uint32_t n), ref_t2(const uint32_t *a, uint32_t n);
extern float bc_t3(uint32_t n), ref_t3(uint32_t n);

int main(void)
{
    static uint32_t a[1000];
    uint64_t n, c0, c, a2 = 0, b2 = 0;
    int bad = 0;
    for (n = 0; n < 1000u; n++) a[n] = (uint32_t)(n * 2654435761u);
    for (n = 1; n <= 200u; n++) {               /* the hand-written one: count and answer known */
        uint64_t want = n * (n + 1u) / 2u + 7u * n + 5u * (n / 2u), r;
        c0 = __bc_cnt[0];
        r = bc_t1(n);
        c = __bc_cnt[0] - c0;
        if (r != want || c != 5u + 10u * n + n / 2u) {
            printf("FAIL bc_t1(%llu): %llu (want %llu), %llu instructions (want %llu)\n", (unsigned long long)n,
                   (unsigned long long)r, (unsigned long long)want, (unsigned long long)c,
                   (unsigned long long)(5u + 10u * n + n / 2u));
            bad = 1;
        }
    }
    for (n = 1; n <= 1000u; n++) {              /* a loop with no data-dependent branch: a + b n exactly (n > 0) */
        uint32_t r, q;
        c0 = __bc_cnt[0];
        r = bc_t2(a, (uint32_t)n);
        c = __bc_cnt[0] - c0;
        q = ref_t2(a, (uint32_t)n);
        if (r != q) { printf("FAIL bc_t2(%llu) = %08x, plain %08x\n", (unsigned long long)n, r, q); bad = 1; }
        if (n == 1) a2 = c;
        else if (n == 2) { b2 = c - a2; a2 -= b2; }
        else if (c != a2 + b2 * n) { printf("FAIL bc_t2(%llu): %llu instructions, not %llu + %llu n\n", (unsigned long long)n,
                                            (unsigned long long)c, (unsigned long long)a2, (unsigned long long)b2); bad = 1; break; }
    }
    printf("bc_t2: %llu + %llu n instructions\n", (unsigned long long)a2, (unsigned long long)b2);
    for (n = 0; n <= 500u; n++) {               /* floats, compares, a call: the same answers, bit for bit */
        float r = bc_t3((uint32_t)n), q = ref_t3((uint32_t)n);
        if (memcmp(&r, &q, sizeof r)) { printf("FAIL bc_t3(%llu) = %a, plain %a\n", (unsigned long long)n, r, q); bad = 1; }
    }
    printf("%s (%u blocks)\n", bad ? "selftest FAILED" : "selftest ok", __bc_nbb);
    return bad;
}
