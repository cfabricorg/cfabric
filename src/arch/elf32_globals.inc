/* --- Global layout records -------------------------------------------------- */
typedef struct {
    uint32_t data_off, size, value, max_end;
    uint16_t shndx;
    int      sym;
} Grec;

typedef struct {
    uint32_t offset;
    uint8_t  kind;
    uint32_t id;
    int64_t  addend;
} Drel;

static Buf  s_data;
/* Dynamic section indices for .data/.bss, filled in before globals stream. */
static uint16_t s_sec_data, s_sec_bss;
static uint32_t s_bss_len;
static Grec *s_grecs;
static uint32_t s_grec_count, s_grec_cap;
static Drel *s_drels;
static uint32_t s_drel_count, s_drel_cap;

static int *s_core_sym;
static int *s_global_rec;
static int *s_extern_sym;

static char s_cur_name[CF_IDENT_SIZE + 2];

static void core_symbol_name(uint32_t id, char *out, size_t cap) {
    const IPCore *core = &g_cf.cores[id];
    if (core->is_static && !core->is_asm) snprintf(out, cap, "cf.static.fn.%u", id);
    else snprintf(out, cap, "%s", core->name);
}

static void global_symbol_name(const GlobalVar *var, char *out, size_t cap) {
    if (var->is_static) snprintf(out, cap, "cf.static.data.%u", (unsigned)(var - g_cf.globals));
    else snprintf(out, cap, "%s", var->name);
}

static void extern_symbol_name(const ExternFn *sym, char *out, size_t cap) {
    const char *spelling = sym->name;
    if (sym->asm_label) spelling = g_cf.str_pool + sym->asm_label - 1;
    snprintf(out, cap, "%s", spelling);
}

static int extern_sym(uint32_t id) {
    if (s_extern_sym[id] >= 0) return s_extern_sym[id];
    const ExternFn *ef = &g_cf.externs[id];
    extern_symbol_name(ef, s_cur_name, sizeof(s_cur_name));
    uint32_t name = str_intern(&s_strtab, s_cur_name);
    int sym = sym_add(name, SHN_UNDEF, 0, 0, ef->weak ? STB_WEAK_ : STB_GLOBAL_,
                      ef->is_var ? STT_OBJECT : STT_FUNC, 0);
    s_extern_sym[id] = sym;
    return sym;
}

/* --- Global data / bss streaming -------------------------------------------- */
static void g_begin(void *ctx, const GlobalVar *var, bool initialized) {
    (void)ctx;
    uint32_t align = var->alignment ? var->alignment : cf_type_align(var->type);
    if (align < 1) align = 1;
    if (s_grec_count == s_grec_cap) {
        uint32_t cap = s_grec_cap ? s_grec_cap * 2 : 128;
        Grec *p = realloc(s_grecs, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        s_grecs = p;
        s_grec_cap = cap;
    }
    s_global_rec[var - g_cf.globals] = (int)s_grec_count;
    Grec *rec = &s_grecs[s_grec_count++];
    memset(rec, 0, sizeof(*rec));
    rec->data_off = var->data_off;
    rec->size     = var->byte_size;
    rec->sym      = -1;
    rec->max_end = rec->data_off + rec->size;
    if (s_grec_count > 1) {
        uint32_t previous = s_grecs[s_grec_count - 2].max_end;
        if (previous > rec->max_end) rec->max_end = previous;
    }
    if (initialized) {
        buf_pad(&s_data, align);
        rec->shndx = s_sec_data;
        rec->value = s_data.len;
    } else {
        s_bss_len = (s_bss_len + align - 1) & ~(align - 1);
        rec->shndx = s_sec_bss;
        rec->value = s_bss_len;
        s_bss_len += var->byte_size;
    }
}

static void g_zeros(void *ctx, uint32_t count) { (void)ctx; buf_zeros(&s_data, count); }

static void g_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    (void)ctx;
    buf_bytes(&s_data, bytes, count);
}

static void g_pointer(void *ctx, const GlobalInit *init) {
    (void)ctx;
    if (s_drel_count == s_drel_cap) {
        uint32_t cap = s_drel_cap ? s_drel_cap * 2 : 128;
        Drel *p = realloc(s_drels, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        s_drels = p;
        s_drel_cap = cap;
    }
    s_drels[s_drel_count++] = (Drel){s_data.len, init->sym_kind, init->sym_id, init->val};
    buf_zeros(&s_data, cf_mem_width(init->mem_kind));
}

static void g_end(void *ctx, const GlobalVar *var) { (void)ctx; (void)var; }
static void g_static_bss(void *ctx, uint32_t size) { (void)ctx; s_bss_len = size; }

static int core_symbol(uint32_t id) { return s_core_sym[id]; }

static int global_symbol(uint32_t id) {
    int index = s_global_rec[cf_global_definition(id)];
    return index < 0 ? -1 : s_grecs[index].sym;
}

/* The object writer streams globals in offset order. Search backwards
 * from the last possible start, stopping once no earlier range can cover
 * off. Equal starts prefer the first record, as in the original layout. */
static Grec *grec_at(uint32_t off) {
    uint32_t lo = 0, hi = s_grec_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s_grecs[mid].data_off <= off) lo = mid + 1;
        else hi = mid;
    }
    Grec *best = NULL;
    while (lo && s_grecs[lo - 1].max_end > off) {
        Grec *r = &s_grecs[--lo];
        if (best && r->data_off < best->data_off) break;
        if (off - r->data_off < r->size) best = r;
    }
    return best;
}
