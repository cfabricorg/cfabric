#ifndef CFPKG_FMT_H
#define CFPKG_FMT_H
#include <stdio.h>
#include "toml.h"
#include "provider.h"
typedef struct {
    int indent, calls, controls, signatures, prototypes, casts, ternary_before;
    int ternary_after, cases, labels, brace_line, initializer_spaces;
    int preserve_header_expressions, preserve_macro_calls, unary_parens;
    int member_pointers, attributed_prototypes, macro_bodies, multiply_parens;
    int pointer_left, pointer_right, continuation, condition, width;
    int indent_extern, indent_unbraced, negation_parens;
    const char **foreach_macros, **tight_calls, **type_names;
} CStyle;

typedef struct {
    const char *comment;
    int commas, assignment, trim, indent, braces, block_comments;
} FmtLayout;

typedef struct {
    const char *name;
    CfPkgTomlValue *settings;
    char **command;
    FmtLayout layout;
} FmtLanguage;

typedef struct {
    char *root;
    CfPkgTomlValue *settings;
    const char *language;
    CStyle c;
    FmtLanguage languages[CFPKG_PROVIDER_MAX];
} FmtConfig;

void fmt_list_styles(void);
FmtConfig fmt_config(const char *file, const char *style, const char *start,
                     int no_config, const char *language);
int fmt_indent_arg(const char *arg);
FmtLanguage *fmt_language(FmtConfig *cfg, const char *name);
FmtLayout fmt_layout(const char *lang, int compact, int idiomatic);
void format_language(FILE *out, const char *src, const char *lang,
                     FmtLayout layout, int indent);
void format_c(FILE *out, const char *src, const CStyle *style);
int cfpkg_cmd_fmt(int argc, char **argv);
#endif
