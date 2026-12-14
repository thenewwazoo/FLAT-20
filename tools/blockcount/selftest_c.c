/* SPDX-License-Identifier: GPL-3.0-only */
/* tools/blockcount's self-test (run.py --selftest), compiled code: built twice, instrumented (bc_*) and plain (ref_*,
 * -DBC_REF), and the answers must agree bit for bit. bc_t2's loop has no branch that depends on the data, so its count
 * must be exactly a + b n; bc_t3 branches on floats (fcmp: the flags across block heads) and calls a function. */
#include <stdint.h>
#ifdef BC_REF
#define bc_t2 ref_t2
#define bc_t3 ref_t3
#define bc_t3_inner ref_t3_inner
#endif
uint32_t bc_t2(const uint32_t *a, uint32_t n)
{
    uint32_t i, h = 2166136261u;
    for (i = 0; i < n; i++)
        h = (h ^ a[i]) * 16777619u;
    return h;
}
__attribute__((noinline)) float bc_t3_inner(float x) { return x > 1.f ? x * 0.5f : x + 0.25f; }
float bc_t3(uint32_t n)
{
    float a = 0.f;
    uint32_t i;
    for (i = 0; i < n; i++) {
        a = bc_t3_inner(a + (float)(i & 7u) * 0.3f);
        if (a < 0.6f) a += 0.01f;
        else if (a > 1.2f) a -= 0.02f;
    }
    return a;
}
