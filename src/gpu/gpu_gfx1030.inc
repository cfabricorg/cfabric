/* Native RDNA2 lowering for a group of dense Chapel forall/foreach dots.
 * HSA wave32, 128 threads per group. One 192-byte by-value argument:
 * x, y (u64 device pointers), cols, batch, count, input_rows (u32), then
 * up to ten {w: u64, rows: u32, output offset in floats: u32} records.
 * input_rows packs one 3-bit starting x row per matrix, low first.
 * Zero shares x across all matrices. Batch 1..8 consumes plain BF16.
 * Batch 0 requests one indexed vector, cols a positive multiple of
 * 128, output offset bit 31 selects 64-element rather than 16-element
 * scale groups. The byte address calculation discards that flag.
 * Blocks concatenate ceil(rows/4) for each matrix. Shapes are positive
 * and each span fits 32-bit byte offsets. No implicit arguments or LDS. */
typedef struct { uint32_t words[1024]; unsigned n; } GfxCode;

static void gfx_word(GfxCode *c, uint32_t word) {
    if (c->n >= 1024) cf_die(0, "gfx1030 code buffer exceeded");
    c->words[c->n++] = word;
}

static unsigned gfx_branch(GfxCode *c, unsigned op) {
    unsigned at = c->n;
    gfx_word(c, op << 16);
    return at;
}

static void gfx_target(GfxCode *c, unsigned at, unsigned target) {
    c->words[at] |= (target - at - 1) & 0xffff;
}

/* SOP2: literals beyond inline constants occupy the following dword. */
static void gfx_sop(GfxCode *c, unsigned op, unsigned dst, unsigned a, unsigned b) {
    gfx_word(c, op << 24 | dst << 16 | b << 8 | a);
}

static void gfx_add_ptr(GfxCode *c, unsigned dst, unsigned base, unsigned add) {
    gfx_sop(c, 0x80, dst, base, add);
    gfx_sop(c, 0x82, dst+1, base+1, 128);
}

static void gfx_advance(GfxCode *c, unsigned pair, unsigned bytes) {
    gfx_sop(c, 0x80, pair, pair, 255);
    gfx_word(c, bytes);
    gfx_sop(c, 0x82, pair+1, pair+1, 128);
}

static void gfx_back(GfxCode *c, unsigned target) {
    unsigned at = gfx_branch(c, 0xbf82);
    gfx_target(c, at, target);
}

/* v2/v3 are the byte offsets within one wave. Issue the whole tile before
 * consuming a load. Use independent FP32 sums, sharing each widened BF16
 * weight across the active tokens. Preserve increasing k within a lane. */
static void gfx_dots(GfxCode *c, unsigned tokens, unsigned steps) {
    for (unsigned k = 0; k < steps; k++) {
        gfx_word(c, 0xdc288000 | (64*k));  /* global_load_ushort */
        gfx_word(c, (8+k)<<24 | 20<<16 | 2);
        for (unsigned t = 0; t < tokens; t++) {
            gfx_word(c, 0xdc308000 | (128*k)); /* global_load_dword */
            gfx_word(c, (12+k*tokens+t)<<24 | (22+2*t)<<16 | 3);
        }
    }
    for (unsigned k = 0; k < steps; k++) {
        unsigned pending = (steps-k-1)*(tokens+1);
        gfx_word(c, 0xbf8c3f70 | pending); /* s_waitcnt vmcnt */
        gfx_word(c, 0x34000090 | (8+k)<<17 | (8+k)<<9);
        for (unsigned t = 0; t < tokens; t++)
            gfx_word(c, 0x56000100 | (4+t)<<17 | (8+k)<<9 | (12+k*tokens+t));
    }
}

static unsigned gfx_tile(GfxCode *c, unsigned tokens, unsigned next) {
    unsigned steps = tokens == 1 ? 4 : 2;
    /* s4:5 weight row, s8:9 x, s10:11 y, s6 and s14 byte strides. */
    gfx_word(c, 0xbe940404); /* s_mov_b64 s[20:21], s[4:5] */
    gfx_word(c, 0xbe960408); /* s_mov_b64 s[22:23], s[8:9] */
    for (unsigned t = 1; t < tokens; t++) gfx_add_ptr(c, 22+2*t, 20+2*t, 14);
    for (unsigned t = 0; t < tokens; t++) gfx_word(c, 0x7e000280 | (4+t)<<17);
    gfx_word(c, 0xbe91030c); /* s17 = columns remaining */
    unsigned loop = c->n;
    gfx_word(c, 0xbf09ff11); gfx_word(c, steps*32);
    unsigned tail = gfx_branch(c, 0xbf84);
    gfx_dots(c, tokens, steps);
    gfx_advance(c, 20, 64*steps);
    for (unsigned t = 0; t < tokens; t++) gfx_advance(c, 22+2*t, 128*steps);
    gfx_word(c, 0x8091ff11); gfx_word(c, steps*32);
    gfx_back(c, loop);

    gfx_target(c, tail, c->n);
    unsigned rest = c->n;
    gfx_word(c, 0xbf068011); /* s17 == 0 */
    unsigned reduce = gfx_branch(c, 0xbf85);
    gfx_word(c, 0x7d880211); /* vcc = s17 > lane */
    gfx_word(c, 0xbe923c6a); /* s_and_saveexec_b32 s18, vcc_lo */
    gfx_dots(c, tokens, 1);
    gfx_word(c, 0xbefe0312); /* restore exec_lo */
    gfx_word(c, 0xbf0ba011); /* s17 <= 32 */
    unsigned done = gfx_branch(c, 0xbf85);
    gfx_advance(c, 20, 64);
    for (unsigned t = 0; t < tokens; t++) gfx_advance(c, 22+2*t, 128);
    gfx_word(c, 0x8091a011);
    gfx_back(c, rest);

    unsigned fold = c->n;
    gfx_target(c, reduce, c->n);
    gfx_target(c, done, c->n);
    /* Only lane xor 16 crosses a DPP row. Share its LGKM wait across
     * tokens, then fold the remaining pairs directly in the VALU. */
    gfx_word(c, 0x3a1006c0); /* v8 = lane byte offset xor 64 */
    for (unsigned t = 0; t < tokens; t++) {
        gfx_word(c, 0xdacc0000); /* ds_bpermute_b32 */
        gfx_word(c, (12+t)<<24 | (4+t)<<8 | 8);
    }
    gfx_word(c, 0xbf8cc07f);
    for (unsigned t = 0; t < tokens; t++)
        gfx_word(c, 0x06000100 | (4+t)<<17 | (12+t)<<9 | (4+t));
    for (unsigned d = 8; d; d >>= 1) {
        for (unsigned v = 4; v < 4+tokens; v++) {
            gfx_word(c, 0x060000fa | v<<17 | v<<9); /* v_add_f32_dpp */
            gfx_word(c, 0xff016000 | d<<8 | v); /* row_xmask:d */
        }
    }
    gfx_word(c, 0x7d840280); /* lane == 0 */
    gfx_word(c, 0xbe923c6a);
    gfx_word(c, 0x7e100280);
    for (unsigned t = 0; t < tokens; t++) {
        gfx_word(c, 0xdc708000);
        gfx_word(c, 0x000a0008 | (4+t)<<8);
        gfx_add_ptr(c, 10, 10, 6);
    }
    gfx_word(c, 0xbefe0312);
    for (unsigned t = 0; t < tokens; t++) gfx_add_ptr(c, 8, 8, 14);
    gfx_word(c, 0x808d800d | tokens<<8);
    gfx_back(c, next);
    return fold;
}

/* A single-vector, indexed storage variant of the Chapel projection.
 * A 32-float codebook precedes the rows. For each 128 weights, lane i
 * reads nibbles i+32*j from one u16. BF16 scales follow the 64 bytes of
 * indices, one per 16 or 64 elements. Keep the table in wave registers.
 * The two layouts use the same dot product and reduction order. */
static void gfx_indexed(GfxCode *c, unsigned group, unsigned reduce) {
    unsigned stride = 64 + 256/group;
    gfx_word(c, 0x90038703); /* row offset in blocks */
    gfx_word(c, 0x9303ff03); gfx_word(c, stride);
    gfx_word(c, 0x8003ff03); gfx_word(c, 128);
    gfx_add_ptr(c, 20, 4, 3);
    if (group == 16) {
        gfx_word(c, 0x2c0e0284); /* v7 = (lane >> 4) * 2 */
        gfx_word(c, 0x340e0e81);
    } else gfx_word(c, 0x7e0e0280);
    gfx_word(c, 0xbe91030c);
    gfx_word(c, 0x7e080280);
    unsigned loop = c->n;
    gfx_word(c, 0xdc288000); gfx_word(c, 0x08140002);
    for (unsigned j = 0; j < 128/group; j += group == 16 ? 2 : 1) {
        gfx_word(c, 0xdc288040 + 2*j);
        gfx_word(c, ((9+j*group/32)<<24) | 0x140007);
    }
    for (unsigned j = 0; j < 4; j++) {
        gfx_word(c, 0xdc308000 + 128*j);
        gfx_word(c, ((13+j)<<24) | 0x080003);
    }
    gfx_advance(c, 20, stride);
    gfx_advance(c, 8, 512);
    gfx_word(c, 0xbf8c3f70 | (group == 16 ? 8 : 6)); /* codes and table ready */
    for (unsigned j = 0; j < 4; j++) {
        unsigned v = 16+j; /* v16 still holds x[3], use v6 instead */
        if (!j) v = 6;
        gfx_word(c, 0x3600108f | v<<17);
        if (j != 3) gfx_word(c, 0x2c101084);
        gfx_word(c, 0x34000082 | v<<17 | v<<9);
        gfx_word(c, 0xdacc0000); gfx_word(c, v<<24 | 5<<8 | v);
    }
    gfx_word(c, 0xbf8c3f70);
    for (unsigned j = 0; j < 4; j++) {
        unsigned scale = 9+(32*j/group)*group/32;
        if (group == 16 || !(j&1))
            gfx_word(c, 0x34000090 | scale<<17 | scale<<9);
        gfx_word(c, 0x10000100 | (13+j)<<17 | scale<<9 | (13+j));
    }
    gfx_word(c, 0xbf8cc07f);
    for (unsigned j = 0; j < 4; j++)
        gfx_word(c, 0x56080100 | (j ? 16+j : 6)<<9 | (13+j));
    gfx_word(c, 0x8091ff11); gfx_word(c, 128);
    gfx_word(c, 0xbf068011);
    unsigned again = gfx_branch(c, 0xbf84);
    gfx_target(c, again, loop);
    gfx_word(c, 0xbe8d0381); /* one output vector */
    gfx_back(c, reduce);
}

static void gfx_projection(GfxCode *c) {
    /* s0:1 kernarg pointer, s2 workgroup x, v0 local thread x. */
    gfx_word(c, 0xf40c0200); gfx_word(c, 0xfa000000);
    gfx_word(c, 0xbe8303a0);
    unsigned scan = c->n;
    gfx_word(c, 0xf4080100); gfx_word(c, 0x06000000);
    gfx_word(c, 0xbf8cc07f);
    gfx_word(c, 0x80108306); /* blocks = (rows+3)/4 */
    gfx_word(c, 0x90108210);
    gfx_word(c, 0xbf0a1002);
    unsigned found = gfx_branch(c, 0xbf85);
    gfx_word(c, 0x80821002);
    gfx_word(c, 0x80039003);
    gfx_word(c, 0x900f830f); /* next input row selector */
    gfx_word(c, 0x808e810e);
    gfx_word(c, 0xbf06800e);
    unsigned outside = gfx_branch(c, 0xbf85);
    gfx_back(c, scan);
    gfx_target(c, found, c->n);
    gfx_word(c, 0x8f028202); /* row = block*4 + first_thread/32 */
    gfx_word(c, 0x7e060500);
    gfx_word(c, 0x90038503);
    gfx_word(c, 0x80020302);
    gfx_word(c, 0xbf090602);
    unsigned padding = gfx_branch(c, 0xbf85);
    gfx_word(c, 0xbf06800f); /* shared input fast path */
    unsigned shared = gfx_branch(c, 0xbf85);
    gfx_word(c, 0x8710870f); /* s16 = s15 & 7 */
    gfx_word(c, 0x93100c10); /* x row * cols */
    gfx_word(c, 0x8f108210);
    gfx_add_ptr(c, 8, 8, 16);
    gfx_target(c, shared, c->n);
    gfx_word(c, 0x93030c02);
    gfx_word(c, 0xbe930307); /* preserve output offset and storage flag */
    gfx_word(c, 0x80070207);
    gfx_word(c, 0x8f078207);
    gfx_add_ptr(c, 10, 10, 7);
    gfx_word(c, 0x8f068206);
    gfx_word(c, 0x8f0e820c);
    gfx_word(c, 0x3602009f); /* lane = thread x & 31 */
    gfx_word(c, 0x34040281);
    gfx_word(c, 0x34060282);
    gfx_word(c, 0xbf06800d); /* batch zero selects indexed storage */
    unsigned indexed = gfx_branch(c, 0xbf85);
    gfx_word(c, 0x8f038103);
    gfx_add_ptr(c, 4, 4, 3);
    unsigned next = c->n;
    gfx_word(c, 0xbf06800d);
    unsigned finish = gfx_branch(c, 0xbf85);
    /* Select once per tile. The last two or three states reuse the
     * same matrix walk instead of running separate single-token dots. */
    unsigned tile[5];
    for (unsigned n = 4; n >= 2; n--) {
        gfx_word(c, 0xbf09800d | n<<8); /* s_cmp_ge_u32 s13, n */
        tile[n] = gfx_branch(c, 0xbf85);
    }
    unsigned reduce = gfx_tile(c, 1, next);
    for (unsigned n = 2; n <= 4; n++) {
        gfx_target(c, tile[n], c->n);
        gfx_tile(c, n, next);
    }
    gfx_target(c, indexed, c->n);
    gfx_word(c, 0xdc308000); gfx_word(c, 0x05040003); /* codebook */
    gfx_word(c, 0xbf09ff13); gfx_word(c, 0x80000000); /* offset bit 31 */
    unsigned compact = gfx_branch(c, 0xbf85);
    gfx_indexed(c, 16, reduce);
    gfx_target(c, compact, c->n);
    gfx_indexed(c, 64, reduce);
    gfx_target(c, outside, c->n);
    gfx_target(c, padding, c->n);
    gfx_target(c, finish, c->n);
    gfx_word(c, 0xbbfd0000); /* s_waitcnt_vscnt null, 0 */
    gfx_word(c, 0xbf810000);
}

/* Little-endian ELF64 HSA v4. Keep metadata, descriptor and executable
 * pages separate. All offsets are relative to the image, no relocations. */
static void gfx_put(unsigned off, uint64_t value, unsigned n) {
    for (unsigned i = 0; i < n; i++) s_gpu_src[off+i] = (char)(value >> (8*i));
}

static void gfx_segment(unsigned i, unsigned type, unsigned flags,
                        unsigned pos, unsigned size, unsigned align) {
    unsigned p = 64 + 56*i;
    gfx_put(p,type,4); gfx_put(p+4,flags,4);
    for (unsigned j = 8; j <= 24; j += 8) gfx_put(p+j,pos,8);
    gfx_put(p+32,size,8); gfx_put(p+40,size,8); gfx_put(p+48,align,8);
}

static const char gfx_names[] =
    "\0.note\0.rodata\0.text\0.dynstr\0.dynsym\0.hash\0.dynamic\0.shstrtab\0.symtab\0";

static void gfx_section(unsigned i, const char *name, unsigned type, unsigned flags,
                        unsigned pos, unsigned size, unsigned link, unsigned info,
                        unsigned align, unsigned stride) {
    unsigned p = 8192 + 64*i, n = 1;
    while (n < sizeof(gfx_names) && strcmp(name, gfx_names+n))
        n += 1 + (unsigned)strlen(gfx_names+n);
    if (n >= sizeof(gfx_names)) cf_die(0, "missing gfx1030 section name");
    gfx_put(p,n,4); gfx_put(p+4,type,4); gfx_put(p+8,flags,8);
    if (flags & 2) gfx_put(p+16,pos,8);
    gfx_put(p+24,pos,8); gfx_put(p+32,size,8);
    gfx_put(p+40,link,4); gfx_put(p+44,info,4);
    gfx_put(p+48,align,8); gfx_put(p+56,stride,8);
}

/* MessagePack strings and unsigned integers in NT_AMDGPU_METADATA. */
static void gfx_string(unsigned *p, const char *s) {
    unsigned n = (unsigned)strlen(s);
    if (n < 32) s_gpu_src[(*p)++] = (char)(0xa0+n);
    else { s_gpu_src[(*p)++] = (char)0xd9; s_gpu_src[(*p)++] = (char)n; }
    memcpy(s_gpu_src+*p,s,n);
    *p += n;
}

static void gfx_num(unsigned *p, const char *key, unsigned n) {
    gfx_string(p,key);
    if (n >= 128) s_gpu_src[(*p)++] = (char)0xcc;
    s_gpu_src[(*p)++] = (char)n;
}

static unsigned gfx_note(void) {
    unsigned p = 532;
    s_gpu_src[p++] = (char)0x83;
    gfx_string(&p,"amdhsa.version");
    s_gpu_src[p++] = (char)0x92; s_gpu_src[p++] = 1; s_gpu_src[p++] = 1;
    char target[] = "amdgcn-amd-amdhsa--gfx1030";
    target[sizeof(target)-2] += g_cf.gpu_gfx103x - 1;
    gfx_string(&p,"amdhsa.target"); gfx_string(&p,target);
    gfx_string(&p,"amdhsa.kernels");
    s_gpu_src[p++] = (char)0x91; s_gpu_src[p++] = (char)0x8b;
    gfx_string(&p,".name"); gfx_string(&p,"cf_k_0");
    gfx_string(&p,".symbol"); gfx_string(&p,"cf_k_0.kd");
    gfx_num(&p,".kernarg_segment_size",192);
    gfx_num(&p,".kernarg_segment_align",8);
    gfx_num(&p,".group_segment_fixed_size",0);
    gfx_num(&p,".private_segment_fixed_size",0);
    gfx_num(&p,".wavefront_size",32);
    gfx_num(&p,".sgpr_count",32);
    gfx_num(&p,".vgpr_count",20);
    gfx_num(&p,".max_flat_workgroup_size",128);
    gfx_string(&p,".args");
    s_gpu_src[p++] = (char)0x91; s_gpu_src[p++] = (char)0x83;
    gfx_num(&p,".offset",0); gfx_num(&p,".size",192);
    gfx_string(&p,".value_kind"); gfx_string(&p,"by_value");
    gfx_put(512,7,4); gfx_put(516,p-532,4); gfx_put(520,32,4);
    memcpy(s_gpu_src+524,"AMDGPU",7);
    return ((p+3)&~3u)-512;
}

static void gfx1030_emit(void) {
    GfxCode c = {0};
    gfx_projection(&c);
    const unsigned code = 4*c.n;
    if (code > 3840) cf_die(0, "gfx1030 projection exceeds code page");
    s_gpu_len = 8192 + 10*64;
    memset(s_gpu_src,0,s_gpu_len);
    memcpy(s_gpu_src,"\177ELF\002\001\001\100\002",9);
    gfx_put(16,3,2); gfx_put(18,224,2); gfx_put(20,1,4);
    /* EF_AMDGPU_MACH_AMDGCN_GFX103x is not sequential after gfx1033. */
    static const uint8_t machines[] = {0x36,0x37,0x38,0x39,0x3e,0x3d,0x45};
    gfx_put(32,64,8); gfx_put(40,8192,8); gfx_put(48,machines[g_cf.gpu_gfx103x-1],4);
    gfx_put(52,64,2); gfx_put(54,56,2); gfx_put(56,4,2);
    gfx_put(58,64,2); gfx_put(60,10,2); gfx_put(62,8,2);
    /* Tag the otherwise unused gap after the program headers so static
     * embedders can reject an older group layout at compile time. */
    memcpy(s_gpu_src+448,"CFQLUT01",8);
    unsigned note = gfx_note();
    gfx_segment(0,1,4,0,4096,4096);
    gfx_segment(1,1,5,4096,4096,4096);
    gfx_segment(2,2,4,1536,96,8);
    gfx_segment(3,4,4,512,note,4);
    gfx_section(1,".note",7,2,512,note,0,0,4,0);
    gfx_section(2,".rodata",1,2,2048,64,0,0,64,0);
    gfx_section(3,".text",1,6,4096,code,0,0,256,0);
    gfx_section(4,".dynstr",3,2,1024,18,0,0,1,0);
    gfx_section(5,".dynsym",11,2,1088,72,4,1,8,24);
    gfx_section(6,".hash",5,2,1216,24,5,0,4,4);
    gfx_section(7,".dynamic",6,2,1536,96,4,0,8,16);
    gfx_section(8,".shstrtab",3,0,1664,sizeof(gfx_names),0,0,1,0);
    gfx_section(9,".symtab",2,0,1792,72,4,1,8,24);
    memcpy(s_gpu_src+1664,gfx_names,sizeof(gfx_names));
    memcpy(s_gpu_src+1024,"\0cf_k_0\0cf_k_0.kd",18);
    gfx_put(1112,1,4); gfx_put(1116,0x12,1); gfx_put(1118,3,2);
    gfx_put(1120,4096,8); gfx_put(1128,code,8);
    gfx_put(1136,8,4); gfx_put(1140,0x11,1); gfx_put(1141,3,1);
    gfx_put(1142,2,2); gfx_put(1144,2048,8); gfx_put(1152,64,8);
    memcpy(s_gpu_src+1792,s_gpu_src+1088,72);
    gfx_put(1216,1,4); gfx_put(1220,3,4); gfx_put(1224,1,4); gfx_put(1232,2,4);
    const unsigned dynamic[] = {4,1216,5,1024,6,1088,10,18,11,24};
    for (unsigned i = 0; i < 10; i++) gfx_put(1536+8*i,dynamic[i],8);
    /* Kernel descriptor: wave32, 24 allocated VGPRs, IEEE FP32, two
     * user SGPRs for kernarg, then workgroup_id_x, no private segment. */
    gfx_put(2048+8,192,4); gfx_put(2048+16,4096-2048,8);
    gfx_put(2048+48,0xe0af0002,4); gfx_put(2048+52,0x84,4);
    gfx_put(2048+56,0x408,2);
    for (unsigned i = 0; i < c.n; i++) gfx_put(4096+4*i,c.words[i],4);
    for (unsigned i = code; i < 4096; i+=4) gfx_put(4096+i,0xbf9f0000,4);
}
