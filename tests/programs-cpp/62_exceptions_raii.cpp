#include <cstdio>
#include <memory>
#include <string>

static int constructed = 0;
static int destroyed = 0;

struct Guard {
    Guard(int id) : id_(id) { constructed++; }
    ~Guard() { destroyed++; }
    int id() const { return id_; }
private:
    int id_;
};

static int may_throw(int x) {
    Guard g(x);
    if (x < 0) throw std::string("negative");
    if (x == 0) throw 42;
    return x * 2;
}

int main() {
    int resultsum = 0;
    for (int i = -1; i <= 2; i++) {
        try {
            resultsum += may_throw(i);
        } catch (const std::string &s) {
            std::printf("caught string %s\n", s.c_str());
        } catch (int e) {
            std::printf("caught int %d\n", e);
        }
    }
    {
        std::unique_ptr<int> p(new int(17));
        std::shared_ptr<int> q(new int(25));
        resultsum += *p + *q;
    }
    std::printf("sum=%d constructed=%d destroyed=%d\n", resultsum, constructed, destroyed);
    return 0;
}
