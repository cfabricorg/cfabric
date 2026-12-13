int main(void) {
    auto acc = 0;
    for (int i = 1; i <= 10; i++) {
        acc += i * i;
    }
    std::cout << acc << std::endl;
    return 0;
}
