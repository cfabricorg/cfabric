/* XDP_PASS leaves the packet on the normal network path. */
__attribute__((section("xdp")))
int pass(void *ctx) {
    return 2;
}
