/* The first eight bytes encode the account count. This example accepts
 * instructions with no accounts and returns custom error 1 otherwise. */
unsigned long entrypoint(unsigned char *input) {
    unsigned long count = *(unsigned long *)input;
    return count == 0 ? 0 : 1;
}
