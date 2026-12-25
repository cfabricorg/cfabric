#ifndef CF_ANALYSIS_H
#define CF_ANALYSIS_H

#include "frontend.h"
#include "cfabric.h"

typedef void (*CfFunctionVisitor)(unsigned core, const char *name, const char *path, unsigned line, void *user);
typedef void (*CfOccurrenceVisitor)(unsigned core, const char *name, const char *path,
    unsigned line, unsigned start, unsigned end, bool definition, void *user);

bool cf_analysis_supported(CfLanguage language);
/* Run in a fresh compiler process. Errors use the existing diagnostic callback
 * and may exit the worker, just like the normal CLI. Never emits or runs code. */
int cf_analyze_source(CfLanguage language, const char *source, const char *path,
                      const char *root, CfDiagnosticHandler diagnostic, CfFunctionVisitor function,
                      CfOccurrenceVisitor occurrence, void *user);
/* Record exact source provenance only for unchanged preprocessor spans. */
void cf_analysis_span(size_t offset, size_t length, unsigned file, unsigned line);
void cf_analysis_occurrence(unsigned core, unsigned token, bool definition);
int cf_analyze_c(const char *source);
void cf_analyze_c_functions(CfFunctionVisitor function, void *user);

#endif
