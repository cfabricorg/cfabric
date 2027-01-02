#define _POSIX_C_SOURCE 200809L
#include "render.h"
#include <string.h>

static void field(FILE *out, const char *key, const char *value) {
    fprintf(out, ",\"%s\":", key);
    json_quote(out, value);
}

void render_json(FILE *out, Module *modules, const char *query, const char *owner) {
    bool first = true;
    fputs("[", out);
    for (Module *m = modules; m; m = m->next) {
        bool module = query && !strcmp(query, "modules");
        for (Symbol *s = m->symbols; module || s; s = s->next) {
            if (!module && query) {
                if (owner && (!*s->owner || strcmp(s->owner, owner))) continue;
                if (!strcmp(query, "methods") && strcmp(s->kind, "method")) continue;
                if (!strcmp(query, "fields") && strcmp(s->kind, "field") && strcmp(s->kind, "property"))
                    continue;
                if (!strcmp(query, "classes") && strcmp(s->kind, "class") && strcmp(s->kind, "interface"))
                    continue;
                if (!strcmp(query, "structs") && strcmp(s->kind, "struct")) continue;
                if (!strcmp(query, "enums") && strcmp(s->kind, "enum")) continue;
                if (!strcmp(query, "unions") && strcmp(s->kind, "union")) continue;
                if (!strcmp(query, "functions") && strcmp(s->kind, "function")) continue;
            }
            if (!first) fputc(',', out);
            first = false;
            fputs("\n  {\"package\":", out);
            json_quote(out, m->package);
            field(out, "version", m->version);
            field(out, "path", m->path);
            field(out, "language", m->language);
            field(out, "analysis",
                  !module && !strcmp(m->language, "c") && strcmp(s->kind, "function") ? "outline"
                                                                                      : m->analysis);
            if (!module) {
                field(out, "kind", s->kind);
                field(out, "name", s->name);
                field(out, "owner", s->owner);
                field(out, "signature", s->signature);
                field(out, "comment", s->comment);
                fprintf(out, ",\"line\":%u", s->line);
            }
            fputc('}', out);
            if (module) break;
        }
    }
    fputs("\n]\n", out);
}

static void escape(FILE *out, const char *p) {
    for (; *p; p++) {
        switch (*p) {
        case '<':
            fputs("&lt;", out);
            break;
        case '>':
            fputs("&gt;", out);
            break;
        case '&':
            fputs("&amp;", out);
            break;
        case '"':
            fputs("&quot;", out);
            break;
        default:
            fputc(*p, out);
        }
    }
}

static void plain(FILE *out, const char *s, bool info) {
    if (!info)
        escape(out, s);
    else
        for (; *s; s++)
            fputc((unsigned char)*s < 32 ? ' ' : *s, out);
}

void render_text(FILE *out, Module *modules, const char *title, bool info) {
    if (info)
        fputs("\037\nFile: index.info,  Node: Top,  Up: (dir)\n\n", out);
    else
        fputs("# ", out);
    plain(out, title, info);
    fputs("\n\n", out);
    unsigned i = 0;
    if (info) {
        fputs("* Menu:\n\n", out);
        for (Module *m = modules; m; m = m->next) {
            fprintf(out, "* Module %u:: ", ++i);
            plain(out, m->package, true);
            fputc('/', out);
            plain(out, m->path, true);
            fputc('\n', out);
        }
    }
    i = 0;
    for (Module *m = modules; m; m = m->next) {
        if (info)
            fprintf(out, "\037\nFile: index.info,  Node: Module %u,  Up: Top\n\n", ++i);
        else
            fputs("## ", out);
        plain(out, m->package, info);
        fputc('/', out);
        plain(out, m->path, info);
        fprintf(out, " (%s, %s)\n\n", m->language, m->analysis);
        for (Symbol *s = m->symbols; s; s = s->next) {
            if (!info) fputs("### ", out);
            if (*s->owner) {
                plain(out, s->owner, info);
                fputc('.', out);
            }
            plain(out, s->name, info);
            fprintf(out, " · %s · L%u\n\n", s->kind, s->line);
            if (*s->signature) {
                fputs("    ", out);
                if (info)
                    plain(out, s->signature, true);
                else {
                    for (const char *c = s->signature; *c; c++) {
                        fputc(*c, out);
                        if (*c == '\n') fputs("    ", out);
                    }
                }
                fputs("\n\n", out);
            }
            if (*s->comment) {
                plain(out, s->comment, info);
                fputs("\n\n", out);
            }
        }
    }
}

static void source(FILE *out, Module *m, unsigned i, bool compact) {
    /* Keep large projects readable offline without creating two DOM nodes
     * per line up front. The viewer adds line links when opening a listing. */
    if (compact) {
        fputs("<details><summary>Source code</summary><pre data-raw>\n", out);
        escape(out, m->source);
        fputs("</pre></details>", out);
        return;
    }
    fputs("<details><summary>Source code</summary><pre>", out);
    unsigned n = 0;
    char *p = m->source;
    while (*p) {
        char *end = strchr(p, '\n');
        if (end) *end = 0;
        n++;
        fprintf(out, "<span id='m%uL%u'><a href='#m%uL%u'>%u</a>", i, n, i, n, n);
        escape(out, p);
        fputs("</span>", out);
        if (!end) break;
        *end = '\n';
        p = end + 1;
    }
    fputs("</pre></details>", out);
}

void render_html(FILE *out, Module *modules, const char *title, bool custom) {
    fputs("<!doctype html><html lang='en'><meta charset='utf-8'><meta name='viewport' "
          "content='width=device-width,initial-scale=1'><title>",
          out);
    escape(out, title);
    fputs("</title><style>"
#include "style.inc"
          "</style>",
          out);
    if (custom) fputs("<link rel='stylesheet' href='custom.css'>", out);
    fputs("<body><nav aria-label='API navigation'><div class='tools'><a class='brand' "
          "href='#top'>", out);
    escape(out, title);
    fputs("</a><input type='search' aria-label='Filter "
          "modules and symbols' placeholder='Search names and paths'></div><div "
          "id='browse'><small>Files</small>",
          out);
    const char *last = "";
    unsigned i = 0, packages = 0, count = 0;
    size_t bytes = 0;
    for (Module *m = modules; m; m = m->next) {
        bytes += strlen(m->source);
        if (strcmp(last, m->package)) {
            packages++;
            last = m->package;
            fputs("<h3>", out);
            escape(out, last);
            fputs(" <em>", out);
            escape(out, m->version);
            fputs("</em></h3>", out);
        }
        fprintf(out, "<a class='file' href='#m%u'>", ++i);
        escape(out, m->path);
        fputs("</a>", out);
        for (Symbol *s = m->symbols; s; s = s->next)
            count++;
    }
    fputs("</div></nav><main id='top'><header><small>API reference</small><h1>", out);
    escape(out, title);
    fprintf(out,
            "</h1>%u package%s &nbsp; / &nbsp; %u files &nbsp; / &nbsp; %u symbols</header><p hidden "
            "id='empty'>No matches</p>",
            packages, packages == 1 ? "" : "s", i, count);
    i = 0;
    for (Module *m = modules; m; m = m->next) {
        fprintf(out, "<section id='m%u'><small>%s · %s</small><h2>", ++i, m->language, m->analysis);
        escape(out, m->package);
        fputs(" / ", out);
        escape(out, m->path);
        fputs("</h2>", out);
        unsigned ordinal = 0;
        for (Symbol *s = m->symbols; s; s = s->next) {
            fprintf(out, "<article id='m%uS%u'><a href='#m%uL%u'>L%u ↗</a><em>%s</em> <strong>", i, ++ordinal,
                    i, s->line, s->line, s->kind);
            if (*s->owner) {
                escape(out, s->owner);
                fputc('.', out);
            }
            escape(out, s->name);
            fputs("</strong><code>", out);
            escape(out, s->signature);
            fputs("</code>", out);
            if (*s->comment) {
                fputs("<p>", out);
                escape(out, s->comment);
                fputs("</p>", out);
            }
            fputs("</article>", out);
        }
        source(out, m, i, bytes > 1024 * 1024);
        fputs("</section>", out);
    }
    fputs("</main><script>"
#include "doc/view.inc"
          "</script></body></html>\n",
          out);
}
