#ifndef CF_SWIFT_DIAG_H
#define CF_SWIFT_DIAG_H

void sw_die(int line, const char *fmt, ...) __attribute__((noreturn));
void sw_diag_at(int line, int column, const char *fmt, ...)
    __attribute__((noreturn));

#endif /* CF_SWIFT_DIAG_H */
