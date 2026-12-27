#include <cstdio>
#include <cstdint>

enum Mode {
    OP_NONE = 0,
    OP_ADD_E = 10,
    OP_MUL_E
};

struct Vec3 {
    double x, y, z;
};

struct Entity {
    uint8_t tag;
    int32_t id;
    Vec3 pos;
};

static double dot3(const Vec3 *a, const Vec3 *b) {
    return a->x * b->x + a->y * b->y + a->z * b->z;
}

int main() {
    Vec3 v1 = { 1.0, 2.0, 3.0 };
    Vec3 v2 = { 4.0, 5.0, 6.0 };
    Entity e;
    e.tag = 7;
    e.id  = OP_MUL_E;
    e.pos = v1;

    Entity list[3];
    for (int i = 0; i < 3; i++) {
        list[i].tag = (uint8_t)(i + 1);
        list[i].id  = i * 10;
        list[i].pos.x = (double)i;
        list[i].pos.y = (double)(i + 1);
        list[i].pos.z = (double)(i + 2);
    }

    double d = dot3(&e.pos, &v2) + dot3(&list[2].pos, &v1);
    std::printf("%u %d %d %.2f\n",
           (unsigned)sizeof(Vec3),
           (int)e.tag, e.id, d);
    return 0;
}
