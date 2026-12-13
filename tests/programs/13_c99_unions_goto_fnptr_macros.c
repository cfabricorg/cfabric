#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

/* 1. Function-like macros, #, ##, #elif, and full #if constant expressions */
#define VER_MAJOR 2
#define VER_MINOR 5
#define ADD_MUL(a, b, c) (((a) + (b)) * (c))
#define MAX2(x, y) ((x) > (y) ? (x) : (y))
#define STR(x) #x
#define CAT(a, b) a##b

#if VER_MAJOR == 1
#define CFG_TAG 100
#elif (VER_MAJOR == 2) && (VER_MINOR >= 5) && !defined(NON_EXISTENT)
#define CFG_TAG 250
#else
#define CFG_TAG 999
#endif

/* 2. Unions & nested structs */
typedef union {
    uint32_t u;
    float    f;
    uint8_t  b[4];
} FloatBits;

typedef struct {
    int x;
    int y;
    int z;
} Vec3;

/* 3. Function pointers (typedef, arrays, struct fields, callbacks & libc qsort!) */
typedef int (*BinOp)(int, int);

static int op_add(int a, int b) { return a + b; }
static int op_mul(int a, int b) { return a * b; }
static int op_sub(int a, int b) { return a - b; }

static int apply_op(int (*fn)(int, int), int x, int y) {
    return (*fn)(x, y);
}

static BinOp g_ops[3] = { op_add, &op_mul, op_sub };

static int cmp_i32_asc(const void *pa, const void *pb) {
    int32_t a = *(const int32_t *)pa;
    int32_t b = *(const int32_t *)pb;
    return (a > b) - (a < b);
}

/* 4. static function-local variables */
static int next_id(int step) {
    static int counter = 100;
    counter += step;
    return counter;
}

/* 5. goto & user labels (nested loop escape + cleanup pattern) */
static int find_pair_sum(int target) {
    int found = -1;
    for (int i = 1; i <= 10; i++) {
        for (int j = 1; j <= 10; j++) {
            if (i * i + j * j == target) {
                found = i * 100 + j;
                goto done;
            }
        }
    }
done:
    return found;
}

/* 6. Global designated initializers */
static Vec3 g_v = { .z = 30, .x = 10 };
static int g_arr[6] = { [4] = 44, [1] = 11, 22 };

int main(void) {
    int CAT(val_, 1) = ADD_MUL(3, 4, 5);
    printf("macro=%d max=%d cfg=%d str=%s\n", val_1, MAX2(17, 42), CFG_TAG, STR(cfabric_c99));
    printf("quoted=%s empty=[%s]\n", STR(call("a,b", '\\')), STR());

    /* Union type punning (IEEE-754 1.5f == 0x3FC00000).  The byte view is
     * printed as a sum and a round trip so the result is the same whichever
     * byte order the target has. */
    FloatBits fb;
    fb.f = 1.5f;
    uint32_t fb_back;
    memcpy(&fb_back, fb.b, sizeof fb_back);
    printf("union=0x%08X bytesum=%u sz=%zu roundtrip=%d\n",
           fb.u, (unsigned)(fb.b[0] + fb.b[1] + fb.b[2] + fb.b[3]),
           sizeof(FloatBits), fb_back == fb.u);

    /* Local designated initializers */
    Vec3 lv = { .y = 77, .x = 33 };
    int la[5] = { [3] = 300, [0] = 100 };
    printf("desig_g=%d,%d,%d g_arr=%d,%d,%d,%d\n", g_v.x, g_v.y, g_v.z, g_arr[0], g_arr[1], g_arr[2], g_arr[4]);
    printf("desig_l=%d,%d,%d l_arr=%d,%d,%d\n", lv.x, lv.y, lv.z, la[0], la[1], la[3]);

    /* Static local persistence */
    printf("static=%d,%d,%d\n", next_id(5), next_id(10), next_id(1));

    /* goto */
    printf("goto=%d,%d\n", find_pair_sum(25), find_pair_sum(999));

    /* Function pointers: direct call, (*fp)(), global table, and libc qsort callback! */
    int (*fp)(int, int) = op_mul;
    printf("fnptr=%d,%d,%d,%d\n",
           fp(6, 7), apply_op(op_add, 12, 30), g_ops[0](4, 5), g_ops[2](20, 8));

    int32_t nums[8] = { 42, -7, 19, 0, 100, 3, -7, 15 };
    qsort(nums, 8, sizeof(int32_t), cmp_i32_asc);
    printf("qsort=%d,%d,%d,%d,%d,%d,%d,%d\n",
           nums[0], nums[1], nums[2], nums[3], nums[4], nums[5], nums[6], nums[7]);

    return 0;
}
