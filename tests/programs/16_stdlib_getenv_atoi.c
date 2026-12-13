/* 16. stdlib.h FFI coverage: getenv with a real signature.
 *
 * getenv used to be missing from the virtual stdlib.h, so every call went
 * through an implicit `int getenv()` -- zero declared parameters -- and the
 * argument arrived in the wrong place: a NULL/garbage name pointer, segfaulting
 * inside libc. This program is environment-independent: missing variables must
 * come back NULL, PATH must be non-NULL, and the atoi family must parse. */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    char *missing = getenv("CFABRIC_DEFINITELY_NOT_SET_7Q2Z");
    char *path    = getenv("PATH");

    printf("missing_is_null=%d path_nonnull=%d\n",
           missing == (void *)0, path != (void *)0);

    printf("atoi=%d atol=%ld atoll=%lld\n",
           atoi("42xyz"), atol("-900000000"), atoll("90123456789012345"));

    printf("abs=%d exit_ok=%d\n", abs(-17), EXIT_SUCCESS == 0);
    return 0;
}
