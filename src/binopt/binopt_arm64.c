#include "binopt.h"
#include "arm64_dec.h"
#include "../arch/cf_macho.h"
#include "util.h"
#include "policy.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __APPLE__
#include <spawn.h>
#include <sys/wait.h>
#include <crt_externs.h>
#endif

static int is_pow2_u32(uint32_t v, uint8_t *out_shift) {
    if (v < 2u || (v & (v - 1u)) != 0) return 0;
    uint8_t s = 0;
    while ((v >> s) > 1u) s++;
    *out_shift = s;
    return 1;
}

void cf_binopt_arm64_buf(uint32_t *insns, size_t count, cf_binopt_stats_t *stats) {
    cf_binopt_stats_t local;
    memset(&local, 0, sizeof(local));
    local.total_insns = (uint64_t)count;

    if (!insns || count == 0) {
        if (stats) *stats = local;
        return;
    }

    /* Mark direct branch targets so we never fold across a target boundary. */
    uint8_t *is_target = (uint8_t *)calloc(count, 1);
    for (size_t i = 0; i < count; i++) {
        arm64_insn_t d;
        arm64_decode(insns[i], &d);
        if (d.op == ARM64_OP_BRANCH && d.branch_off != 0) {
            int64_t target_idx = (int64_t)i + (d.branch_off / 4);
            if (target_idx >= 0 && (size_t)target_idx < count && is_target) {
                is_target[target_idx] = 1;
            }
        }
    }

    for (size_t i = 0; i < count; i++) {
        arm64_insn_t d;
        arm64_decode(insns[i], &d);

        /* 1. Self-move elimination: MOV Xd, Xd (64-bit only, rd != XZR) */
        if (d.op == ARM64_OP_MOV_REG && d.sf == 1 && d.rd == d.rm && d.rd != 31) {
            insns[i] = ARM64_INSN_NOP;
            local.self_mov_eliminated++;
            continue;
        }

        /* 2. Zero-immediate arithmetic: ADD/SUB Xd, Xd, #0 (64-bit, rd != SP) */
        if ((d.op == ARM64_OP_ADD_IMM || d.op == ARM64_OP_SUB_IMM) &&
            d.sf == 1 && d.imm == 0 && d.rd == d.rn && d.rd != 31) {
            insns[i] = ARM64_INSN_NOP;
            local.zero_arith_eliminated++;
            continue;
        }

        /* Pairwise peepholes (require i + 1 < count and i + 1 not a branch target) */
        if (i + 1 < count && (!is_target || !is_target[i + 1])) {
            arm64_insn_t next;
            arm64_decode(insns[i + 1], &next);

            /* 3. Strength reduction: MOVZ Xk, #pow2; MUL Xd, Xn, Xk -> LSL */
            if (d.op == ARM64_OP_MOVZ && d.shift == 0 && d.rd != 31 &&
                next.op == ARM64_OP_MUL && next.sf == d.sf) {
                uint8_t lsl_shift = 0;
                if (is_pow2_u32(d.imm, &lsl_shift)) {
                    if (next.rm == d.rd && next.rn != d.rd) {
                        insns[i + 1] = arm64_encode_lsl_imm(next.sf, next.rd, next.rn, lsl_shift);
                        local.strength_reduced++;
                    } else if (next.rn == d.rd && next.rm != d.rd) {
                        insns[i + 1] = arm64_encode_lsl_imm(next.sf, next.rd, next.rm, lsl_shift);
                        local.strength_reduced++;
                    }
                }
            }

            /* 4. Dead write before immediate overwrite: MOVZ/MOV_REG Xd, ...; MOVZ Xd, ... */
            if ((d.op == ARM64_OP_MOVZ || d.op == ARM64_OP_MOV_REG) &&
                d.sf == 1 && d.rd != 31 &&
                next.op == ARM64_OP_MOVZ && next.sf == 1 && next.rd == d.rd) {
                insns[i] = ARM64_INSN_NOP;
                local.dead_write_eliminated++;
            }
        }
    }

    free(is_target);
    if (stats) *stats = local;
}

int cf_binopt_file(const char *in_path, const char *out_path,
                   int verbose, cf_binopt_stats_t *out_stats) {
    FILE *fp = fopen(in_path, "rb");
    if (!fp) {
        fprintf(stderr, "binopt: cannot open '%s'\n", in_path);
        return 1;
    }

    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize < (long)sizeof(struct mach_header_64)) {
        fprintf(stderr, "binopt: '%s' is too small\n", in_path);
        fclose(fp);
        return 1;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsize);
    if (!buf) {
        fclose(fp);
        return 1;
    }
    if (fread(buf, 1, (size_t)fsize, fp) != (size_t)fsize) {
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    const struct mach_header_64 *hdr = (const struct mach_header_64 *)buf;
    if (hdr->magic != MH_MAGIC_64 || hdr->cputype != CPU_TYPE_ARM64) {
        fprintf(stderr, "binopt: '%s' is not a 64-bit ARM64 Mach-O binary\n", in_path);
        free(buf);
        return 1;
    }

    uint64_t text_off = 0, text_size = 0;
    size_t cmd_off = sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        if (cmd_off + 8 > (size_t)fsize) break;
        uint32_t cmd = *(const uint32_t *)(buf + cmd_off);
        uint32_t cmdsize = *(const uint32_t *)(buf + cmd_off + 4);
        if (cmdsize < 8 || cmd_off + cmdsize > (size_t)fsize) break;

        if (cmd == LC_SEGMENT_64 && cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg =
                (const struct segment_command_64 *)(buf + cmd_off);
            if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                const struct section_64 *sects =
                    (const struct section_64 *)(buf + cmd_off + sizeof(struct segment_command_64));
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    if (strncmp(sects[s].sectname, "__text", 16) == 0) {
                        text_off = sects[s].offset;
                        text_size = sects[s].size;
                        break;
                    }
                }
            }
        }
        cmd_off += cmdsize;
    }

    if (text_size == 0 || text_off + text_size > (uint64_t)fsize || (text_size % 4) != 0) {
        fprintf(stderr, "binopt: could not locate valid __TEXT,__text in '%s'\n", in_path);
        free(buf);
        return 1;
    }

    cf_binopt_stats_t stats;
    cf_binopt_arm64_buf((uint32_t *)(buf + text_off), (size_t)(text_size / 4), &stats);
    if (out_stats) *out_stats = stats;

    if (!cf_write_file(out_path, buf, (size_t)fsize)) {
        fprintf(stderr, "binopt: cannot write '%s': %s\n", out_path, strerror(errno));
        free(buf);
        return 1;
    }
    free(buf);

    chmod(out_path, 0755);

#ifdef __APPLE__
    /* Re-sign ad-hoc so macOS allows executing the modified Mach-O binary. */
    cf_safe_check_exec("codesign");
    char *args[] = {"codesign", "-f", "-s", "-", "--", (char *)out_path, NULL};
    pid_t pid;
    if (!posix_spawnp(&pid, args[0], NULL, NULL, args, *_NSGetEnviron())) {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
#endif

    if (verbose) {
        fprintf(stderr,
                "binopt: %llu insns | self-mov: %llu, zero-arith: %llu, dead-write: %llu, strength-red: %llu\n",
                (unsigned long long)stats.total_insns,
                (unsigned long long)stats.self_mov_eliminated,
                (unsigned long long)stats.zero_arith_eliminated,
                (unsigned long long)stats.dead_write_eliminated,
                (unsigned long long)stats.strength_reduced);
    }

    return 0;
}
