/* Regression: a core whose stack frame was 16 bytes too small.
 *
 * k() allocates locals plus three spills. The spill base and the local base each
 * round up to 16 bytes, but the frame size was computed as an independent sum
 * that did not include that padding, so one local landed at offset 368 in a
 * 368-byte frame. The emitted code then wrote into the CALLER's frame: the JIT
 * path aborted on CFabric's own stack canary *after* printing the correct
 * answer, while -c produced a perfectly good object file.
 *
 * Found by tests/fuzz/fuzz_diff.py (int family, seed 13, case 56). Kept verbatim as
 * generated: reducing it further risked losing the spill/local layout that makes
 * it reproduce. tools/frame_check.py asserts the invariant it violates.
 */
#include <stdint.h>
#include <stdio.h>

static uint64_t hf1(uint32_t a, uint64_t b) {
    uint64_t t = (uint64_t)a + (uint64_t)b;
    t ^= t >> 3;
    return (uint64_t)t * 871u;
}

static uint64_t hf2(uint32_t a, uint64_t b) {
    uint64_t t = (uint64_t)a + (uint64_t)b;
    t ^= t >> 16;
    return (uint64_t)t * 335u;
}

typedef uint32_t FuzzT;
struct Shadow { uint32_t a; };
enum { SHADOW = 3 };
typedef struct { uint32_t a; uint16_t b; uint8_t c; } Rec;
struct Bits { unsigned lo:5; unsigned hi:7; };
static Rec rec_make(uint32_t a) {
    Rec r = { a, (uint16_t)(a ^ 0x55u), (uint8_t)(a >> 3) };
    return r;
}
static uint64_t rec_sum(Rec r) {
    return (uint64_t)r.a + r.b + r.c;
}
static uint32_t tent;
static uint32_t tent = 849049u;
static uint32_t tent2 = 597176u;
static uint32_t tent2;
static uint32_t zero_tent;
static uint32_t zero_tent;
static uint32_t arr[16];
static Rec recs[2] = {{1u,2u,3u},{4u,5u,6u}};

static uint64_t k(void) {
    uint64_t h = 1 + (uint64_t)tent + tent2 + zero_tent + recs[0].a + recs[1].c;
    uint32_t v3 = 140141u;
    uint32_t v4 = 590774u;
    uint32_t v5 = 589037u;
    uint32_t v6 = 364822u;
    uint32_t w7 = v4 % 4u;
    while (w7 > 0) {
        w7--;
        h += w7 * 6u;
        if (v3 >= 0xA000u) {
            uint32_t w8 = v6 % 8u;
            while (w8 > 0) {
                w8--;
                h += w8 * 4u;
                arr[12] = (uint32_t)v4;
                h ^= arr[7] * 8u;
                v6 = v6;
                h = h * 131u + (uint64_t)(v6 & 0xFFFFu);
                switch ((uint32_t)(((uint32_t)v6 + (uint32_t)v3)) & 7u) {
                case 0u:
                    h += (uint64_t)(((uint64_t)v6 >> 26)) + 0u;
                    break;
                case 1u:
                    h += (uint64_t)((v4 * 71u + 28u)) + 1u;
                    break;
                case 2u:
                    h += (uint64_t)((v5 ^ 13642u)) + 2u;
                    break;
                default:
                    h ^= (uint64_t)((v5 * 70u + 6u)) + 9u;
                    break;
                }
                switch ((uint32_t)(((uint64_t)v6 >> 20)) & 7u) {
                case 0u:
                    h += (uint64_t)(v5) + 0u;
                    break;
                case 1u:
                    h += (uint64_t)(v5) + 1u;
                    break;
                case 2u:
                    h += (uint64_t)((v4 ^ 11713u)) + 2u;
                    break;
                default:
                    h ^= (uint64_t)(((uint64_t)v3 >> 7)) + 9u;
                    break;
                }
            }
            v5 = v3;
            h = h * 131u + (uint64_t)(v5 & 0xFFFFu);
            uint32_t w9 = v6 % 10u;
            while (w9 > 0) {
                w9--;
                h += w9 * 5u;
                v5 = ((uint64_t)v3 >> 13);
                h = h * 131u + (uint64_t)(v5 & 0xFFFFu);
                struct Bits bf10 = { (unsigned)((v3 * 66u + 16u)) & 31u, (unsigned)((v4 - v4)) & 127u };
                bf10.lo = (bf10.lo + (unsigned)((v6 * 77u + 10u))) & 31u;
                bf10.hi ^= (unsigned)((v4 - v5));
                h += bf10.lo + bf10.hi;
                v3 = (v4 - v5);
                h = h * 131u + (uint64_t)(v3 & 0xFFFFu);
                {
                    typedef uint64_t FuzzT;
                    struct Shadow { uint64_t b; };
                    enum { SHADOW = 7 };
                    FuzzT t = (FuzzT)(v6);
                    struct Shadow s = { (uint64_t)((v6 ^ 19243u)) };
                    h += (uint64_t)t + s.b + SHADOW;
                }
                struct Shadow sh11 = { (uint32_t)((v3 * 93u + 17u)) };
                h += (uint64_t)sh11.a + (uint64_t)(FuzzT)((v6 - v4)) + SHADOW;
            }
        } else {
            uint32_t w12 = v6 % 10u;
            while (w12 > 0) {
                w12--;
                h += w12 * 3u;
                arr[10] = (uint32_t)v4;
                h ^= arr[5] * 7u;
                v3 = ((uint64_t)v5 >> 31);
                h = h * 131u + (uint64_t)(v3 & 0xFFFFu);
            }
            v3 = (v3 * 7u + 17u);
            h = h * 131u + (uint64_t)(v3 & 0xFFFFu);
            v4 = v5;
            h = h * 131u + (uint64_t)(v4 & 0xFFFFu);
            v5 = v5;
            h = h * 131u + (uint64_t)(v5 & 0xFFFFu);
            Rec r13 = { (uint32_t)(((uint32_t)v5 + (uint32_t)v4)), (uint16_t)(v4), (uint8_t)(v4) };
            Rec r13_c = r13;
            r13_c.a ^= (uint32_t)((v5 ^ 55081u));
            h += rec_sum(r13) + rec_sum(r13_c) + recs[((v3 ^ 18514u)) & 1u].a;
        }
        if (((v3 >> 14) & 1u) != 0) {
            Rec r14 = { (uint32_t)(v4), (uint16_t)((v6 * 73u + 7u)), (uint8_t)(v3) };
            Rec r14_c = r14;
            r14_c.a ^= (uint32_t)((v5 - v6));
            h += rec_sum(r14) + rec_sum(r14_c) + recs[((v3 - v3)) & 1u].a;
            Rec r15 = { (uint32_t)(v5), (uint16_t)(v5), (uint8_t)((v6 ^ 7896u)) };
            Rec r15_c = r15;
            r15_c.a ^= (uint32_t)(v6);
            h += rec_sum(r15) + rec_sum(r15_c) + recs[(((uint64_t)v5 >> 25)) & 1u].a;
        } else {
            for (uint32_t i16 = 0; i16 < 3u; i16++) {
                v4 ^= i16 * 16u;
                v6 = ((uint64_t)v6 >> 24);
                h = h * 131u + (uint64_t)(v6 & 0xFFFFu);
                arr[6] = (uint32_t)(v3 * 91u + 27u);
                h ^= arr[13] * 1u;
                Rec r17 = { (uint32_t)(v6), (uint16_t)((v5 - v6)), (uint8_t)((v5 ^ 60963u)) };
                Rec r17_c = r17;
                r17_c.a ^= (uint32_t)(v4);
                h += rec_sum(r17) + rec_sum(r17_c) + recs[((v3 - v6)) & 1u].a;
                v6 = (v3 * 10u + 12u);
                h = h * 131u + (uint64_t)(v6 & 0xFFFFu);
            }
            v5 = (uint16_t)(((uint32_t)v3 + (uint32_t)v4));
        }
        v6 = (uint16_t)((v6 * 75u + 30u));
        {
            typedef uint64_t FuzzT;
            struct Shadow { uint64_t b; };
            enum { SHADOW = 7 };
            FuzzT t = (FuzzT)((v6 * 42u + 14u));
            struct Shadow s = { (uint64_t)(v6) };
            h += (uint64_t)t + s.b + SHADOW;
        }
        struct Shadow sh18 = { (uint32_t)(((uint32_t)v3 + (uint32_t)v5)) };
        h += (uint64_t)sh18.a + (uint64_t)(FuzzT)(v5) + SHADOW;
    }
    v6 = (uint64_t)(((uint64_t)v5 >> 11));
    for (uint32_t i19 = 0; i19 < 2u; i19++) {
        v5 ^= i19 * 5u;
        struct Bits bf20 = { (unsigned)(((uint32_t)v6 + (uint32_t)v3)) & 31u, (unsigned)(v4) & 127u };
        bf20.lo = (bf20.lo + (unsigned)((v3 * 63u + 26u))) & 31u;
        bf20.hi ^= (unsigned)((v6 * 29u + 24u));
        h += bf20.lo + bf20.hi;
        if ((v3 % 2u) < 5u) {
            v5 = ((uint64_t)v5 >> 13);
            h = h * 131u + (uint64_t)(v5 & 0xFFFFu);
            uint32_t *p21 = arr + ((((uint64_t)v6 >> 28)) & 15u);
            *p21 = (uint32_t)((v5 - v5));
            h ^= arr[(v5) & 15u] * 11u;
            if ((v5 & 70u) == 7u) {
                arr[13] = (uint32_t)((uint64_t)v5 >> 19);
                h ^= arr[11] * 10u;
                arr[1] = (uint32_t)((uint64_t)v3 >> 14);
                h ^= arr[2] * 6u;
                arr[9] = (uint32_t)v4;
                h ^= arr[4] * 12u;
                arr[2] = (uint32_t)v5;
                h ^= arr[4] * 10u;
            }
            uint32_t w22 = v3 % 2u;
            while (w22 > 0) {
                w22--;
                h += w22 * 4u;
                v4 = ((uint32_t)v3 + (uint32_t)v4);
                h = h * 131u + (uint64_t)(v4 & 0xFFFFu);
                arr[11] = (uint32_t)(v3 ^ 42892u);
                h ^= arr[2] * 12u;
                arr[6] = (uint32_t)(v6 - v4);
                h ^= arr[3] * 5u;
                Rec r23 = { (uint32_t)(v6), (uint16_t)(v5), (uint8_t)(v6) };
                Rec r23_c = r23;
                r23_c.a ^= (uint32_t)(v6);
                h += rec_sum(r23) + rec_sum(r23_c) + recs[((v5 * 30u + 3u)) & 1u].a;
                arr[1] = (uint32_t)(v5 ^ 22645u);
                h ^= arr[0] * 3u;
            }
        } else {
            for (uint32_t i24 = 0; i24 < 3u; i24++) {
                v6 ^= i24 * 4u;
                v4 = (v3 - v3);
                h = h * 131u + (uint64_t)(v4 & 0xFFFFu);
                v4 = (int32_t)(v3);
                arr[11] = (uint32_t)v4;
                h ^= arr[2] * 12u;
            }
            struct Bits bf25 = { (unsigned)(v3) & 31u, (unsigned)((v5 * 91u + 19u)) & 127u };
            bf25.lo = (bf25.lo + (unsigned)((v4 * 36u + 16u))) & 31u;
            bf25.hi ^= (unsigned)(v5);
            h += bf25.lo + bf25.hi;
            {
                typedef uint64_t FuzzT;
                struct Shadow { uint64_t b; };
                enum { SHADOW = 7 };
                FuzzT t = (FuzzT)(((uint32_t)v5 + (uint32_t)v5));
                struct Shadow s = { (uint64_t)(((uint32_t)v6 + (uint32_t)v6)) };
                h += (uint64_t)t + s.b + SHADOW;
            }
            struct Shadow sh26 = { (uint32_t)((v3 * 4u + 18u)) };
            h += (uint64_t)sh26.a + (uint64_t)(FuzzT)((v3 - v6)) + SHADOW;
        }
        for (uint32_t i27 = 0; i27 < 4u; i27++) {
            v4 ^= i27 * 22u;
            for (uint32_t i28 = 0; i28 < 1u; i28++) {
                v6 ^= i28 * 25u;
                v4 = (v4 - v3);
                h = h * 131u + (uint64_t)(v4 & 0xFFFFu);
                if ((v6 % 10u) == 0) continue;
                if ((i28 + v6) % 7u == 0) continue;
            }
            if ((v6 & 153u) == 0u) {
                {
                    typedef uint64_t FuzzT;
                    struct Shadow { uint64_t b; };
                    enum { SHADOW = 7 };
                    FuzzT t = (FuzzT)(((uint64_t)v6 >> 10));
                    struct Shadow s = { (uint64_t)((v6 * 31u + 15u)) };
                    h += (uint64_t)t + s.b + SHADOW;
                }
                struct Shadow sh29 = { (uint32_t)((v5 * 52u + 30u)) };
                h += (uint64_t)sh29.a + (uint64_t)(FuzzT)(((uint32_t)v5 + (uint32_t)v6)) + SHADOW;
                arr[10] = (uint32_t)v5;
                h ^= arr[12] * 8u;
                v6 = (int64_t)(((uint32_t)v5 + (uint32_t)v5));
                arr[14] = (uint32_t)v4;
                h ^= arr[0] * 1u;
                v6 = (int64_t)(v5);
            } else {
                arr[5] = (uint32_t)(v3 ^ 50434u);
                h ^= arr[13] * 1u;
                arr[14] = (uint32_t)((uint32_t)v3 + (uint32_t)v4);
                h ^= arr[13] * 2u;
                {
                    typedef uint64_t FuzzT;
                    struct Shadow { uint64_t b; };
                    enum { SHADOW = 7 };
                    FuzzT t = (FuzzT)(v5);
                    struct Shadow s = { (uint64_t)(v6) };
                    h += (uint64_t)t + s.b + SHADOW;
                }
                struct Shadow sh30 = { (uint32_t)((v6 ^ 7366u)) };
                h += (uint64_t)sh30.a + (uint64_t)(FuzzT)(v4) + SHADOW;
                v4 = (int64_t)(v3);
                Rec r31 = { (uint32_t)(((uint32_t)v3 + (uint32_t)v6)), (uint16_t)(((uint32_t)v5 + (uint32_t)v4)), (uint8_t)(((uint32_t)v5 + (uint32_t)v6)) };
                Rec r31_c = r31;
                r31_c.a ^= (uint32_t)(((uint64_t)v6 >> 23));
                h += rec_sum(r31) + rec_sum(r31_c) + recs[(v6) & 1u].a;
            }
            if ((i27 + v5) % 2u == 0) continue;
        }
        if ((v6 % 9u) == 0) continue;
        if ((v3 & 246u) == 6u) {
            v6 = ((uint32_t)v6 + (uint32_t)v5);
            h = h * 131u + (uint64_t)(v6 & 0xFFFFu);
            v5 = (uint32_t)((v4 * 66u + 8u));
            Rec r32 = { (uint32_t)((v3 * 41u + 12u)), (uint16_t)(v3), (uint8_t)(v3) };
            Rec r32_c = r32;
            r32_c.a ^= (uint32_t)((v6 - v6));
            h += rec_sum(r32) + rec_sum(r32_c) + recs[(v5) & 1u].a;
            Rec r32_m = rec_make((uint32_t)((v3 - v5)));
            h ^= rec_sum(r32_m);
            if (((v4 >> 0) & 1u) != 0) {
                uint32_t *p33 = arr + ((v4) & 15u);
                *p33 = (uint32_t)(v6);
                h ^= arr[(v4) & 15u] * 29u;
                v3 = v3;
                h = h * 131u + (uint64_t)(v3 & 0xFFFFu);
            } else {
                struct Bits bf34 = { (unsigned)(((uint64_t)v4 >> 32)) & 31u, (unsigned)(((uint32_t)v5 + (uint32_t)v3)) & 127u };
                bf34.lo = (bf34.lo + (unsigned)(((uint64_t)v4 >> 7))) & 31u;
                bf34.hi ^= (unsigned)(v6);
                h += bf34.lo + bf34.hi;
                arr[6] = (uint32_t)(v3 - v5);
                h ^= arr[1] * 12u;
                arr[8] = (uint32_t)((uint64_t)v3 >> 21);
                h ^= arr[1] * 11u;
            }
        } else {
            switch ((uint32_t)((v4 * 12u + 16u)) & 7u) {
            case 0u:
                h += (uint64_t)((v5 * 45u + 23u)) + 0u;
                break;
            case 1u:
                h += (uint64_t)((v6 * 5u + 2u)) + 1u;
                break;
            case 2u:
                h += (uint64_t)(((uint32_t)v5 + (uint32_t)v3)) + 2u;
                break;
            default:
                h ^= (uint64_t)(v6) + 9u;
                break;
            }
            v4 = v5;
            h = h * 131u + (uint64_t)(v4 & 0xFFFFu);
        }
        if ((i19 + v6) % 6u == 0) continue;
    }
    struct Bits bf35 = { (unsigned)(((uint32_t)v5 + (uint32_t)v3)) & 31u, (unsigned)(v4) & 127u };
    bf35.lo = (bf35.lo + (unsigned)(((uint64_t)v6 >> 21))) & 31u;
    bf35.hi ^= (unsigned)(((uint64_t)v5 >> 10));
    h += bf35.lo + bf35.hi;
    return h ^ ((uint64_t)arr[0] << 17);
}

int main(void) {
    printf("%llu\n", (unsigned long long)k());
    return 0;
}
