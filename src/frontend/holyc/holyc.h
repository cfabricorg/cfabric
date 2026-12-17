#ifndef CF_HOLYC_H
#define CF_HOLYC_H

#include "aholyc.h"
#include "cfabric_ir.h"

typedef struct HcLabel HcLabel;
typedef struct {
    Aholyc *cc;
    HcProgram *program;
    HcObj *first, *last, *function;
    IPCore *core;
    HcLabel *labels;
    int line;
    bool exe, indirect_throws;
    uint32_t handler;
    HcObj *pending, *rethrow, *uncaught;
} HcLower;

void hc_lower(Aholyc *cc, HcProgram *program, bool exe, int64_t start);
void *hc_exe_callback(const char *name);
void hc_asm_call(HcLower *p, AholyAsm *block, HcObj **locals, int count);
void hc_asm_body(HcLower *p, AholyAsm *block);
void hc_asm_bind(Aholyc *cc, HcProgram *program);
void hc_asm_emit(HcLower *p, AholyAsm *block);
uint16_t hc_address(HcLower *p, HcObj *var);
uint16_t hc_emit(HcLower *p, uint8_t op, uint8_t flags, uint8_t aux,
                 uint16_t a, uint16_t b, uint16_t c, int32_t imm);

#endif
