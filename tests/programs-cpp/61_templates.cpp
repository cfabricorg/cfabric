#include <cstdio>
#include <string>

template <typename T>
T twice(T x) { return x + x; }

template <typename T>
class Box {
public:
    Box(T v) : v_(v) {}
    T get() const { return v_; }
    void set(T v) { v_ = v; }
private:
    T v_;
};

template <typename T>
class Box<T*> {
public:
    Box(T* p) : p_(p) {}
    T* get() const { return p_; }
    T value() const { return *p_; }
private:
    T* p_;
};

template <int N>
struct Fixed {
    static const int value = N * 2;
};

template <typename T, typename Acc>
Acc fold_sum(T* arr, int n, Acc init) {
    for (int i = 0; i < n; i++) init += arr[i];
    return init;
}

int main() {
    int arr[] = {1, 2, 3, 4};
    Box<int> bi(21);
    Box<double> bd(1.25);
    int pointee = 77;
    Box<int*> bp(&pointee);
    std::printf("%d %.2f %d\n", twice(bi.get()), twice(bd.get()), bp.value());
    std::printf("fixed=%d sum=%d\n", Fixed<21>::value, fold_sum(arr, 4, 0));
    bi.set(5);
    std::printf("bi=%d str=%s\n", bi.get(), twice(std::string("ab")).c_str());
    return 0;
}
