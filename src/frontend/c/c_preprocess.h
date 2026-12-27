#ifndef CFABRIC_C_PREPROCESS_H
#define CFABRIC_C_PREPROCESS_H

#include "cfabric_ir.h"

void cf_pp_emit_str(const char *text);
uint32_t cf_c_store_text(const char *text, size_t length);
CfStr cf_c_metadata_text(const Token *token);
void cf_pp_define_macro(CfStr name, CfStr body, const CfStr *params, int nparams,
                        bool variadic, bool stable);
void cf_pp_define_byte_initializer(CfStr name, const void *value, size_t size);
bool cf_pp_macro_defined(CfStr name);
bool cf_pp_inject_virtual_header(CfStr header);
void cf_pp_reset_virtual_headers(void);
void cf_batch_reserve_pp(void);
void cf_batch_lex_snapshot(void);
bool cf_batch_pp_base_ok(void);

#define DEFINE_MACRO(name, body) cf_pp_define_macro(CF_STR_LIT(name), CF_STR_LIT(body), NULL, -1, false, true)

#endif
