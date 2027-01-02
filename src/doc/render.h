#ifndef CF_RENDER_H
#define CF_RENDER_H
#include "index/catalog.h"
void render_man(FILE *out, Module *module, const char *name, int section);
void render_html(FILE *out, Module *modules, const char *title, bool custom);
void render_text(FILE *out, Module *modules, const char *title, bool info);
void render_json(FILE *out, Module *modules, const char *query, const char *owner);
#endif
