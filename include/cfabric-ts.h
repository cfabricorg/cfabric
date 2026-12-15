#ifndef CFABRIC_TS_H
#define CFABRIC_TS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Symbols provided by a TypeScript shared library. Serialize calls and
 * balance one init/fini pair per host session before unloading the library. */
void cf_ts_init(void);
void cf_ts_fini(void);

typedef struct CfTsString CfTsString;
typedef void *CfTsNativeHandle;

/* String arguments are borrowed for a call. A string return transfers one
 * owned reference to the caller. Handles always remain owned by the host. */
CfTsString *cf_ts_string_from_utf8(const char *bytes, size_t length);
CfTsString *cf_ts_string_retain(CfTsString *text);
void cf_ts_string_release(CfTsString *text);

/* Free the returned UTF-8 buffer with free(). Passing NULL for length
 * requests a C string and rejects embedded NUL by returning NULL. */
char *cf_ts_string_to_utf8(const CfTsString *text, size_t *length);

#ifdef __cplusplus
}
#endif
#endif
