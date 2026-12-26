#ifndef CFPKG_FMT_H
#define CFPKG_FMT_H
#include <stdio.h>
typedef struct {
    int indent, calls, controls, signatures, prototypes, casts, ternary_before;
    int ternary_after, cases, labels, brace_line, initializer_spaces;
    int pointer_left, pointer_right, continuation, condition, width;
} CStyle;

void format_c(FILE *out, const char *src, const CStyle *style);
int cfpkg_cmd_fmt(int argc, char **argv);
#endif
