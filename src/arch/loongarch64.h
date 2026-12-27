#ifndef CF_LOONGARCH64_H
#define CF_LOONGARCH64_H
#include "cfabric_ir.h"
#include "loongarch64_enc.h"

typedef enum {
    LA_LOCAL, LA_LABEL_ADDR, LA_CALL, LA_EXTERNAL_CALL, LA_FUNCTION, LA_EXTERNAL, LA_STRING, LA_GLOBAL
} LaKind;

typedef struct {
    LaKind kind;
    uint32_t offset, target;
} LaRef;

extern LaRef cf_la_refs[MAX_FIXUPS];
extern unsigned cf_la_count;
#endif
