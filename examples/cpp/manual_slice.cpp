// One slice through manual chapters 2-9: references, new/delete,
// struct data, arrays/strings, enum, and file-free C stdlib calls.
#include <iostream>
#include <cstring>

enum Colour { Red, Green = 5, Blue };

struct Point {
    int x;
    int y;
};

void scale(Point &p, int factor) {
    p.x *= factor;
    p.y *= factor;
}

int main() {
    Point origin;
    origin.x = 1;
    origin.y = 2;
    scale(origin, Green);

    int *values = new int[3];
    values[0] = origin.x;
    values[1] = origin.y;
    values[2] = Blue;

    char label[] = "point";
    std::cout << label << " (" << values[0] << "," << values[1]
              << ") len=" << std::strlen(label) << std::endl;

    delete[] values;
    return origin.x == 5 && origin.y == 10 ? 0 : 1;
}
