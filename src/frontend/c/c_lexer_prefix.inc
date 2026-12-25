/* Tokenize a finished prefix while the driver preprocesses the suffix.
 * Token offsets are relative to the preprocessing buffer in both processes. */
#define LEX_PREFIX_LITERALS (512u << 10)
#define LEX_PREFIX_MAX_TOKENS (2u << 20)

typedef struct {
    LexerCursor cursor;
    uint32_t token_count, literal_count;
    char literals[LEX_PREFIX_LITERALS];
} LexPrefixResult;

static struct {
    pid_t owner, child;
    LexPrefixResult *result;
    Token *tokens;
    size_t bytes, split;
} s_lex_prefix;

static bool wait_lex_prefix(void) {
    bool ok = cf_wait_child(s_lex_prefix.child);
    s_lex_prefix.child = 0;
    return ok;
}

static void release_lex_prefix(void) {
    if (s_lex_prefix.owner != getpid()) return;
    if (s_lex_prefix.child) wait_lex_prefix();
    if (s_lex_prefix.result) munmap(s_lex_prefix.result, sizeof(*s_lex_prefix.result));
    if (s_lex_prefix.tokens) munmap(s_lex_prefix.tokens, s_lex_prefix.bytes);
    memset(&s_lex_prefix, 0, sizeof(s_lex_prefix));
}

static void try_lex_prefix(void) {
    if (cf_safe_enabled()) return;
    /* Adjacent strings can cross a newline. A statement terminator between
     * the two halves keeps tokenization independent of the unread suffix. */
    size_t end = s_pp_output.len;
    while (end && isspace((unsigned char)s_pp_output.data[end - 1])) end--;
    if (!end || (s_pp_output.data[end - 1] != ';' && s_pp_output.data[end - 1] != '}')) return;
    s_lex_prefix_target = 0;
    static bool registered;
    if (!registered) {
        if (atexit(release_lex_prefix) != 0) return;
        registered = true;
    }

    /* Leave room for appending the suffix to the same mapping. */
    size_t capacity = s_pp_output.len / 2 + TOKEN_INITIAL_CAPACITY;
    if (capacity > LEX_PREFIX_MAX_TOKENS) capacity = LEX_PREFIX_MAX_TOKENS;
    s_lex_prefix.owner = getpid();
    s_lex_prefix.bytes = capacity * sizeof(Token);
    s_lex_prefix.result = mmap(NULL, sizeof(LexPrefixResult), PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANON, -1, 0);
    if (s_lex_prefix.result == MAP_FAILED) {
        s_lex_prefix.result = NULL;
        return;
    }
    s_lex_prefix.tokens = mmap(NULL, s_lex_prefix.bytes, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANON, -1, 0);
    if (s_lex_prefix.tokens == MAP_FAILED) {
        s_lex_prefix.tokens = NULL;
        release_lex_prefix();
        return;
    }
    s_lex_prefix.split = s_pp_output.len;
    pp_reserve(&s_pp_output, 1);
    s_pp_output.data[s_pp_output.len] = 0;
    pid_t child = fork();
    if (child < 0) {
        release_lex_prefix();
        return;
    }
    if (child > 0) {
        s_lex_prefix.child = child;
        return;
    }

    /* The parent reruns lexing if this speculative worker reports an error. */
    int fd = open("/dev/null", O_WRONLY);
    if (fd < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(1);
    if (fd != STDERR_FILENO) close(fd);
    s_lex_prefix_worker = true;
    g_cf.tokens = s_lex_prefix.tokens;
    s_token_capacity = capacity;
    const char *base = s_pp_output.data;
    LexerCursor cursor = {.line = s_line_map_n ? (uint32_t)s_line_map[0].delta : 1u};
    cursor = tokenize_text(base, base, base + s_pp_output.len, cursor);
    if (g_cf.str_used > LEX_PREFIX_LITERALS) _exit(1);
    LexPrefixResult *out = s_lex_prefix.result;
    out->cursor = cursor;
    out->token_count = g_cf.tok_count;
    out->literal_count = g_cf.str_used;
    if (g_cf.str_used) memcpy(out->literals, g_cf.str_pool, g_cf.str_used);
    _exit(0);
}

static size_t join_lex_prefix(LexerCursor *cursor) {
    if (!s_lex_prefix.child) return 0;
    bool ok = wait_lex_prefix();
    size_t start = 0;
    if (ok) {
        LexPrefixResult *result = s_lex_prefix.result;
        start = s_lex_prefix.split;
        *cursor = result->cursor;
        cursor->line = pp_source_line(cursor->nl, &cursor->map_index);
        if (result->literal_count) cf_store_literal(result->literals, result->literal_count);
        if (s_mapped_tokens) munmap(g_cf.tokens, s_mapped_tokens);
        else free(g_cf.tokens);
        g_cf.tokens = s_lex_prefix.tokens;
        s_lex_prefix.tokens = NULL;
        g_cf.tok_count = result->token_count;
        s_mapped_tokens = s_lex_prefix.bytes;
        s_token_capacity = s_mapped_tokens / sizeof(Token);
    }
    if (cf_safe_getenv("CF_LINK_TRACE"))
        fprintf(stderr, "[lex] %s at byte %zu\n", ok ? "overlapped prefix" : "serial fallback", s_lex_prefix.split);
    release_lex_prefix();
    return start;
}
