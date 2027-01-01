#ifndef CF_DEBUG_LINES_H
#define CF_DEBUG_LINES_H

/* Included after CFState. No changes to the hot Node or Token layouts. */
#define CF_REWRITE_CAP 16384
#define CF_DEBUG_MARK "\n#pragma cf line %u %u\n"
typedef struct { uint32_t file, line; } CfLocation;
typedef struct { uint32_t offset; CfLocation loc; } CfDebugRow;
typedef struct CfDebug {
    struct CfAnalysis *analysis; /* only set by the language-server worker */
    CfLocation current, nodes[MAX_NODES];
    CfLocation *saved;
    CfLocation rewritten[CF_REWRITE_CAP];
    uint32_t image_base, image_offset;
    bool generated;
    size_t saved_capacity;
    char **files;
    uint32_t file_count, file_capacity;
    CfDebugRow *rows, *marks;
    uint32_t count, capacity, mark_count, mark_capacity, next_mark;
} CfDebug;

#ifdef CF_EMBED
/* The embedded API has no object writer. Even unoptimized builds must be
 * linkable without the CLI debug implementation. */
#define CF_DEBUG ((CfDebug *)0)
#define cf_debug_begin(path) ((void)0)
#define cf_debug_end() ((void)0)
#define cf_debug_mark(...) ((void)0)
#define cf_debug_token(...) ((void)0)
#define cf_debug_join_tokens(...) ((void)0)
#define cf_debug_at(...) ((void)0)
#define cf_debug_save(...) ((void)0)
#define cf_debug_load(...) ((void)0)
#define cf_debug_pc(...) ((void)0)
#define cf_debug_core(...) ((void)0)
#else
#define CF_DEBUG (g_cf.debug)

void cf_debug_begin(const char *path);
void cf_debug_end(void);
const char *cf_debug_file_path(void);
void cf_debug_set_file_path(const char *path);
uint32_t cf_debug_file(const char *path);
void cf_debug_location(const char *path, uint32_t line);
void cf_debug_mark(uint32_t offset, uint32_t file, uint32_t line);
void cf_debug_token(uint32_t pp_line);
void cf_debug_join_tokens(uint32_t first, uint32_t end);
void cf_debug_at(uint32_t index, uint32_t line);
void cf_debug_save(size_t start);
void cf_debug_load(size_t start, uint32_t dest, uint32_t count);
void cf_debug_pc(uint32_t offset, CfLocation loc);
void cf_debug_core(const IPCore *core);
void cf_debug_image(FILE *out, uint32_t base);
#endif

#endif
