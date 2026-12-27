/* Core War VM & Assembler — Ring Memory + Redcode-style ASM
 * C++ port of examples/c/corewar.c (algorithm and output identical).
 * Run with: ./cfabric examples/cpp/corewar.cpp --fixed examples/cpp/warriors/imp.red examples/cpp/warriors/dwarf.red
 */
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#define CORE_SIZE   8000
#define MAX_PROCS   64
#define MAX_WARRIORS 8
#define MAX_PROG_LEN 256
#define MAX_CYCLES  80000

enum Op {
    OP_DAT = 0, OP_MOV, OP_ADD, OP_SUB,
    OP_JMP, OP_JMZ, OP_DJN, OP_CMP, OP_SPL
};

enum Mode { MODE_IMM = 0, MODE_DIR, MODE_IND };

struct Cell {
    Op   op;
    Mode ma, mb;
    int  a, b;
};

struct Warrior {
    char name[64];
    int  procs[MAX_PROCS];
    int  head, tail, count;
    int  alive;
};

static Cell    g_core[CORE_SIZE];
static Warrior g_warriors[MAX_WARRIORS];
static int     g_nwarriors = 0;

static int wrap(int x) {
    int r = x % CORE_SIZE;
    return r < 0 ? r + CORE_SIZE : r;
}

static void proc_push(Warrior *w, int pc) {
    if (w->count >= MAX_PROCS) return;
    w->procs[w->tail] = wrap(pc);
    w->tail = (w->tail + 1) % MAX_PROCS;
    w->count++;
}

static int proc_pop(Warrior *w) {
    int pc = w->procs[w->head];
    w->head = (w->head + 1) % MAX_PROCS;
    w->count--;
    return pc;
}

static int resolve_addr(int pc, Mode m, int val) {
    if (m == MODE_DIR) return wrap(pc + val);
    if (m == MODE_IND) {
        int ptr = wrap(pc + val);
        return wrap(ptr + g_core[ptr].b);
    }
    return pc;
}

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static void parse_operand(const char **ps, Mode *m, int *val) {
    const char *s = skip_ws(*ps);
    if (*s == '#')      { *m = MODE_IMM; s++; }
    else if (*s == '@') { *m = MODE_IND; s++; }
    else if (*s == '$') { *m = MODE_DIR; s++; }
    else                { *m = MODE_DIR; }
    *val = (int)std::strtol(s, (char **)&s, 10);
    *ps = s;
}

static Op parse_op(const char *tok) {
    if (std::strcmp(tok, "DAT") == 0) return OP_DAT;
    if (std::strcmp(tok, "MOV") == 0) return OP_MOV;
    if (std::strcmp(tok, "ADD") == 0) return OP_ADD;
    if (std::strcmp(tok, "SUB") == 0) return OP_SUB;
    if (std::strcmp(tok, "JMP") == 0) return OP_JMP;
    if (std::strcmp(tok, "JMZ") == 0) return OP_JMZ;
    if (std::strcmp(tok, "DJN") == 0) return OP_DJN;
    if (std::strcmp(tok, "CMP") == 0) return OP_CMP;
    if (std::strcmp(tok, "SPL") == 0) return OP_SPL;
    std::printf("corewar: unknown opcode '%s'\n", tok);
    std::exit(1);
}

static int load_warrior_file(const char *path, Cell out[], int max_len) {
    std::FILE *f = std::fopen(path, "rb");
    if (!f) { std::printf("corewar: cannot open '%s'\n", path); std::exit(1); }
    char line[256];
    int n = 0;
    while (std::fgets(line, sizeof(line), f) && n < max_len) {
        char *semi = std::strchr(line, ';');
        if (semi) *semi = '\0';
        const char *s = skip_ws(line);
        if (*s == '\0' || *s == '\n' || *s == '\r') continue;

        char op_str[16];
        int oi = 0;
        while (*s && !std::isspace((unsigned char)*s) && oi < 15) {
            op_str[oi++] = (char)std::toupper((unsigned char)*s++);
        }
        op_str[oi] = '\0';

        Cell c = { parse_op(op_str), MODE_DIR, MODE_DIR, 0, 0 };
        s = skip_ws(s);
        if (*s && *s != '\n' && *s != '\r') {
            parse_operand(&s, &c.ma, &c.a);
            s = skip_ws(s);
            if (*s == ',') {
                s++;
                parse_operand(&s, &c.mb, &c.b);
            }
        }
        out[n++] = c;
    }
    std::fclose(f);
    return n;
}

static void step_warrior(Warrior *w) {
    if (!w->alive || w->count == 0) { w->alive = 0; return; }
    int pc = proc_pop(w);
    Cell ir = g_core[pc];
    int addr_a = resolve_addr(pc, ir.ma, ir.a);
    int addr_b = resolve_addr(pc, ir.mb, ir.b);

    switch (ir.op) {
    case OP_DAT:
        if (w->count == 0) w->alive = 0;
        return;
    case OP_MOV:
        if (ir.ma == MODE_IMM) {
            g_core[addr_b].b = ir.a;
        } else {
            g_core[addr_b] = g_core[addr_a];
        }
        proc_push(w, pc + 1);
        return;
    case OP_ADD:
        if (ir.ma == MODE_IMM) g_core[addr_b].b += ir.a;
        else g_core[addr_b].b += g_core[addr_a].b;
        proc_push(w, pc + 1);
        return;
    case OP_SUB:
        if (ir.ma == MODE_IMM) g_core[addr_b].b -= ir.a;
        else g_core[addr_b].b -= g_core[addr_a].b;
        proc_push(w, pc + 1);
        return;
    case OP_JMP:
        proc_push(w, addr_a);
        return;
    case OP_JMZ: {
        int val = (ir.mb == MODE_IMM) ? ir.b : g_core[addr_b].b;
        proc_push(w, (val == 0) ? addr_a : pc + 1);
        return;
    }
    case OP_DJN:
        g_core[addr_b].b--;
        proc_push(w, (g_core[addr_b].b != 0) ? addr_a : pc + 1);
        return;
    case OP_CMP: {
        int va = (ir.ma == MODE_IMM) ? ir.a : g_core[addr_a].b;
        int vb = (ir.mb == MODE_IMM) ? ir.b : g_core[addr_b].b;
        proc_push(w, (va == vb) ? pc + 2 : pc + 1);
        return;
    }
    case OP_SPL:
        proc_push(w, pc + 1);
        proc_push(w, addr_a);
        return;
    }
}

int main(int argc, char **argv) {
    int fixed = 0;
    int arg_off = 1;
    if (argc > 1 && std::strcmp(argv[1], "--fixed") == 0) {
        fixed = 1;
        arg_off = 2;
    }
    if (argc - arg_off < 2) {
        std::printf("Usage: %s [--fixed] <warrior1.red> <warrior2.red> [...]\n", argv[0]);
        return 1;
    }
    std::srand(fixed ? 1u : (unsigned int)std::time(NULL));
    for (int i = 0; i < CORE_SIZE; i++) {
        g_core[i] = Cell{OP_DAT, MODE_IMM, MODE_IMM, 0, 0};
    }

    int starts[MAX_WARRIORS];
    int lens[MAX_WARRIORS];
    Cell progs[MAX_WARRIORS][MAX_PROG_LEN];

    g_nwarriors = argc - arg_off;
    if (g_nwarriors > MAX_WARRIORS) g_nwarriors = MAX_WARRIORS;

    for (int w = 0; w < g_nwarriors; w++) {
        const char *wpath = argv[arg_off + w];
        lens[w] = load_warrior_file(wpath, progs[w], MAX_PROG_LEN);
        int pos = fixed ? ((w * 2000) % CORE_SIZE) : 0;
        if (!fixed) {
            for (int tries = 0; tries < 1000; tries++) {
                pos = std::rand() % CORE_SIZE;
                int ok = 1;
                for (int prev = 0; prev < w; prev++) {
                    int d = (pos - starts[prev] + CORE_SIZE) % CORE_SIZE;
                    int d2 = (starts[prev] - pos + CORE_SIZE) % CORE_SIZE;
                    if (d < lens[prev] + 20 || d2 < lens[w] + 20) { ok = 0; break; }
                }
                if (ok) break;
            }
        }
        starts[w] = pos;
        for (int j = 0; j < lens[w]; j++) {
            g_core[wrap(pos + j)] = progs[w][j];
        }
        Warrior *wr = &g_warriors[w];
        std::memset(wr, 0, sizeof(*wr));
        std::snprintf(wr->name, sizeof(wr->name), "%s", wpath);
        wr->alive = 1;
        proc_push(wr, pos);
        std::printf("Deployed %-28s at %4d (%d cells)\n", wr->name, pos, lens[w]);
    }

    int cyc = 0;
    for (; cyc < MAX_CYCLES; cyc++) {
        int alive_cnt = 0;
        for (int w = 0; w < g_nwarriors; w++) {
            if (g_warriors[w].alive) {
                step_warrior(&g_warriors[w]);
                if (g_warriors[w].alive) alive_cnt++;
            }
        }
        if (alive_cnt <= 1) break;
    }

    int winner = -1, alive_cnt = 0;
    for (int w = 0; w < g_nwarriors; w++) {
        if (g_warriors[w].alive) { winner = w; alive_cnt++; }
    }
    if (alive_cnt == 1) {
        std::printf("Winner after %d cycles: %s\n", cyc, g_warriors[winner].name);
    } else {
        std::printf("Draw after %d cycles (%d alive)\n", cyc, alive_cnt);
    }
    return 0;
}
