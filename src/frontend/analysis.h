#ifndef CF_ANALYSIS_H
#define CF_ANALYSIS_H

#include "frontend.h"
#include "cfabric.h"

typedef void (*CfFunctionVisitor)(const char *name, const char *path, unsigned line, void *user);

bool cf_analysis_supported(CfLanguage language);
/* Run in a fresh compiler process. Errors use the existing diagnostic callback
 * and may exit the worker, just like the normal CLI. Never emits or runs code. */
int cf_analyze_source(CfLanguage language, const char *source, const char *path,
                      CfDiagnosticHandler diagnostic, CfFunctionVisitor function, void *user);
int cf_analyze_c(const char *source);
void cf_analyze_c_functions(CfFunctionVisitor function, void *user);

#endif
