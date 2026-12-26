#ifndef CFPKG_FMT_H
#define CFPKG_FMT_H
#include <stdio.h>
#include "toml.h"
typedef struct {
    int indent, calls, controls, signatures, prototypes, casts, ternary_before;
    int ternary_after, cases, labels, brace_line, initializer_spaces;
    int preserve_header_expressions, preserve_macro_calls, unary_parens;
    int member_pointers, attributed_prototypes, macro_bodies, multiply_parens;
    int pointer_left, pointer_right, continuation, condition, width;
} CStyle;

typedef struct {
    char *root;
    CfPkgTomlValue *settings;
    const char *language;
    CStyle c;
} FmtConfig;

FmtConfig fmt_config(const char *file, const char *style, const char *start, int no_config);
int fmt_indent_arg(const char *arg);
int fmt_indent(CfPkgTomlValue *table, int fallback);
void format_language(FILE *out, const char *src, const char *lang,
                     CfPkgTomlValue *settings, int indent);
void format_c(FILE *out, const char *src, const CStyle *style);
int cfpkg_cmd_fmt(int argc, char **argv);
#endif
