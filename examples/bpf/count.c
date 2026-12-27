/* One per-CPU array entry. Each CPU updates its own packet count. */
unsigned packets[4] __attribute__((section(".maps"))) = {6, 4, 8, 1};
char program_license[] __attribute__((section("license"))) = "MIT";

extern unsigned long *bpf_map_lookup_elem(void *map, const void *key);

__attribute__((section("xdp")))
int count(void *ctx) {
    unsigned key = 0;
    unsigned long *value = bpf_map_lookup_elem(packets, &key);
    if (value) *value += 1;
    return 2;
}
