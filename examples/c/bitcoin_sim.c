/* ============================================================================
 * CFabric Example: Bitcoin-like Network Simulation (Account Ledger + PoW)
 * Demonstrates:
 *   1. Standard FIPS 180-4 double SHA-256 (sha256d) for PoW and Merkle roots
 *   2. Multi-node P2P network simulation (mempool, mining, gossip, validation)
 *   3. Account/balance ledger with nonces, fees, coinbase rewards & halving
 *   4. Deterministic supply-conservation and chain-consensus verification
 *
 * By default stdout is strictly deterministic for cross-engine and bare-metal
 * RV64 verification. Compile with -DBTC_SIM_SELF_TIME to also print live
 * wall-clock rates (tokens/sec, tx/sec, hashes/sec).
 * ============================================================================ */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#ifdef BTC_SIM_SELF_TIME
#include <time.h>
#endif

#define SIM_NODES           8
#define SIM_ACCOUNTS        64
#define SIM_BLOCKS          32
#define SIM_MAX_TX          16   /* 1 coinbase + up to 15 transfers */
#define SIM_MEMPOOL_CAP     64
#define SIM_INITIAL_REWARD  50u
#define SIM_HALVING_BLOCKS  16
#define SIM_POW_ZERO_BITS   6u   /* ~64 sha256d attempts per block */

/* --- Inline byte helpers (avoid <string.h> for freestanding RV64) --- */
static void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
}

static void zero_bytes(uint8_t *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = 0u;
}

static int eq_bytes(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static void put_u32_be(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v >> 24);
    dst[1] = (uint8_t)(v >> 16);
    dst[2] = (uint8_t)(v >> 8);
    dst[3] = (uint8_t)(v);
}

static uint32_t get_u32_be(const uint8_t *src) {
    return ((uint32_t)src[0] << 24) |
           ((uint32_t)src[1] << 16) |
           ((uint32_t)src[2] << 8)  |
           ((uint32_t)src[3]);
}

static uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

/* --- SHA-256 (FIPS 180-4) --- */
static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90beffafu, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void sha256_compress(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = get_u32_be(block + i * 4);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void sha256(const uint8_t *data, uint32_t len, uint8_t out[32]) {
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t buf[64];
    uint32_t pos = 0;

    while (pos + 64u <= len) {
        sha256_compress(state, data + pos);
        pos += 64u;
    }

    uint32_t rem = len - pos;
    zero_bytes(buf, 64u);
    copy_bytes(buf, data + pos, rem);
    buf[rem] = 0x80u;

    if (rem >= 56u) {
        sha256_compress(state, buf);
        zero_bytes(buf, 64u);
    }

    uint64_t bit_len = (uint64_t)len * 8ULL;
    put_u32_be(buf + 56, (uint32_t)(bit_len >> 32));
    put_u32_be(buf + 60, (uint32_t)(bit_len & 0xffffffffULL));
    sha256_compress(state, buf);

    for (int i = 0; i < 8; i++) {
        put_u32_be(out + i * 4, state[i]);
    }
}

static void sha256d(const uint8_t *data, uint32_t len, uint8_t out[32]) {
    uint8_t tmp[32];
    sha256(data, len, tmp);
    sha256(tmp, 32u, out);
}

/* --- Simulation data structures --- */
typedef struct {
    uint32_t from;      /* UINT32_MAX marks coinbase tx */
    uint32_t to;
    uint32_t amount;
    uint32_t fee;
    uint32_t nonce;
} Tx;

typedef struct {
    uint32_t height;
    uint32_t timestamp;
    uint32_t nonce;
    uint32_t tx_count;
    uint8_t  prev_hash[32];
    uint8_t  merkle_root[32];
    uint8_t  hash[32];
    Tx       txs[SIM_MAX_TX];
} Block;

typedef struct {
    uint32_t height;
    uint8_t  tip_hash[32];
    uint64_t balance[SIM_ACCOUNTS];
    uint32_t nonce[SIM_ACCOUNTS];
} NodeState;

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t block_reward_at(uint32_t height) {
    uint32_t halvings = height / (uint32_t)SIM_HALVING_BLOCKS;
    if (halvings >= 32u) return 0u;
    return SIM_INITIAL_REWARD >> halvings;
}

static void hash_tx(const Tx *tx, uint8_t out[32]) {
    uint8_t raw[20];
    put_u32_be(raw + 0,  tx->from);
    put_u32_be(raw + 4,  tx->to);
    put_u32_be(raw + 8,  tx->amount);
    put_u32_be(raw + 12, tx->fee);
    put_u32_be(raw + 16, tx->nonce);
    sha256d(raw, 20u, out);
}

static void compute_merkle_root(const Tx *txs, uint32_t count, uint8_t out[32]) {
    uint8_t layer[SIM_MAX_TX][32];
    uint8_t pair[64];

    if (count == 0u) {
        zero_bytes(out, 32u);
        return;
    }

    for (uint32_t i = 0; i < count; i++) {
        hash_tx(&txs[i], layer[i]);
    }

    uint32_t n = count;
    while (n > 1u) {
        uint32_t next_n = 0;
        for (uint32_t i = 0; i < n; i += 2u) {
            copy_bytes(pair, layer[i], 32u);
            if (i + 1u < n) copy_bytes(pair + 32, layer[i + 1u], 32u);
            else            copy_bytes(pair + 32, layer[i], 32u);
            sha256d(pair, 64u, layer[next_n++]);
        }
        n = next_n;
    }

    copy_bytes(out, layer[0], 32u);
}

static void serialize_header(const Block *blk, uint8_t out[80]) {
    put_u32_be(out + 0,  blk->height);
    put_u32_be(out + 4,  blk->timestamp);
    put_u32_be(out + 8,  blk->nonce);
    put_u32_be(out + 12, blk->tx_count);
    copy_bytes(out + 16, blk->prev_hash, 32u);
    copy_bytes(out + 48, blk->merkle_root, 32u);
}

static int meets_pow_target(const uint8_t hash[32], uint32_t zero_bits) {
    uint32_t full_bytes = zero_bits >> 3;
    uint32_t rem_bits   = zero_bits & 7u;
    for (uint32_t i = 0; i < full_bytes; i++) {
        if (hash[i] != 0u) return 0;
    }
    if (rem_bits != 0u) {
        uint8_t mask = (uint8_t)(0xffu << (8u - rem_bits));
        if ((hash[full_bytes] & mask) != 0u) return 0;
    }
    return 1;
}

static uint64_t hash_prefix_u64(const uint8_t hash[32]) {
    return ((uint64_t)get_u32_be(hash) << 32) | (uint64_t)get_u32_be(hash + 4);
}

static int validate_and_apply_block(NodeState *node, const Block *blk, uint32_t miner_acct) {
    if (blk->height != node->height + 1u) return 0;
    if (!eq_bytes(blk->prev_hash, node->tip_hash, 32u)) return 0;
    if (blk->tx_count == 0u || blk->tx_count > (uint32_t)SIM_MAX_TX) return 0;

    uint8_t expected_merkle[32];
    compute_merkle_root(blk->txs, blk->tx_count, expected_merkle);
    if (!eq_bytes(expected_merkle, blk->merkle_root, 32u)) return 0;

    uint8_t hdr[80];
    uint8_t h[32];
    serialize_header(blk, hdr);
    sha256d(hdr, 80u, h);
    if (!eq_bytes(h, blk->hash, 32u)) return 0;
    if (!meets_pow_target(h, SIM_POW_ZERO_BITS)) return 0;

    /* Validate coinbase + transfer transactions against local ledger */
    const Tx *cb = &blk->txs[0];
    if (cb->from != 0xffffffffu || cb->to != miner_acct) return 0;

    uint64_t total_fees = 0;
    for (uint32_t i = 1; i < blk->tx_count; i++) {
        const Tx *tx = &blk->txs[i];
        if (tx->from >= (uint32_t)SIM_ACCOUNTS || tx->to >= (uint32_t)SIM_ACCOUNTS) return 0;
        if (tx->nonce != node->nonce[tx->from]) return 0;
        uint64_t cost = (uint64_t)tx->amount + (uint64_t)tx->fee;
        if (node->balance[tx->from] < cost) return 0;
        node->balance[tx->from] -= cost;
        node->balance[tx->to]   += (uint64_t)tx->amount;
        node->nonce[tx->from]++;
        total_fees += (uint64_t)tx->fee;
    }

    uint64_t expected_cb = (uint64_t)block_reward_at(blk->height) + total_fees;
    if ((uint64_t)cb->amount != expected_cb) return 0;
    node->balance[cb->to] += (uint64_t)cb->amount;

    node->height = blk->height;
    copy_bytes(node->tip_hash, blk->hash, 32u);
    return 1;
}

int main(void) {
#ifdef BTC_SIM_SELF_TIME
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
#endif

    NodeState *nodes = (NodeState *)malloc((size_t)SIM_NODES * sizeof(NodeState));
    Tx *mempool      = (Tx *)malloc((size_t)SIM_MEMPOOL_CAP * sizeof(Tx));
    Block *blk       = (Block *)malloc(sizeof(Block));
    if (!nodes || !mempool || !blk) return 1;

    uint8_t genesis_hash[32];
    uint8_t genesis_seed[8];
    put_u32_be(genesis_seed + 0, 0x20090103u);
    put_u32_be(genesis_seed + 4, 0x42544330u);
    sha256d(genesis_seed, 8u, genesis_hash);

    for (int i = 0; i < SIM_NODES; i++) {
        nodes[i].height = 0u;
        copy_bytes(nodes[i].tip_hash, genesis_hash, 32u);
        for (int a = 0; a < SIM_ACCOUNTS; a++) {
            nodes[i].balance[a] = 0ULL;
            nodes[i].nonce[a] = 0u;
        }
    }

    uint32_t rng = 0xB17C014Eu;
    uint64_t total_txs = 0;
    uint64_t total_minted = 0;
    uint64_t total_transferred = 0;
    uint64_t total_hashes = 0;
    uint32_t blocks_accepted = 0;

    for (uint32_t h = 1; h <= (uint32_t)SIM_BLOCKS; h++) {
        uint32_t miner_node = xorshift32(&rng) % (uint32_t)SIM_NODES;
        uint32_t miner_acct = (miner_node * 3u + h) % (uint32_t)SIM_ACCOUNTS;
        NodeState *leader = &nodes[miner_node];

        /* Track pending nonce/balance deltas while staging mempool txs */
        uint64_t staged_bal[SIM_ACCOUNTS];
        uint32_t staged_nonce[SIM_ACCOUNTS];
        for (int a = 0; a < SIM_ACCOUNTS; a++) {
            staged_bal[a] = leader->balance[a];
            staged_nonce[a] = leader->nonce[a];
        }

        uint32_t mp_count = 0;
        uint32_t fee_sum = 0;
        uint32_t max_transfers = (uint32_t)SIM_MAX_TX - 1u;

        /* Generate deterministic valid transfer candidates into the mempool */
        for (uint32_t attempt = 0; attempt < (uint32_t)SIM_MEMPOOL_CAP && mp_count < max_transfers; attempt++) {
            uint32_t from = xorshift32(&rng) % (uint32_t)SIM_ACCOUNTS;
            uint32_t to   = xorshift32(&rng) % (uint32_t)SIM_ACCOUNTS;
            if (from == to) to = (to + 1u) % (uint32_t)SIM_ACCOUNTS;
            if (staged_bal[from] < 2ULL) continue;

            uint32_t fee = 1u;
            uint64_t avail = staged_bal[from] - (uint64_t)fee;
            uint32_t amt = 1u + (xorshift32(&rng) % (uint32_t)(avail > 20ULL ? 20ULL : avail));

            mempool[mp_count].from   = from;
            mempool[mp_count].to     = to;
            mempool[mp_count].amount = amt;
            mempool[mp_count].fee    = fee;
            mempool[mp_count].nonce  = staged_nonce[from];

            staged_bal[from] -= (uint64_t)amt + (uint64_t)fee;
            staged_bal[to]   += (uint64_t)amt;
            staged_nonce[from]++;
            fee_sum += fee;
            mp_count++;
        }

        uint32_t reward = block_reward_at(h);
        blk->height    = h;
        blk->timestamp = 1700000000u + h * 600u;
        blk->nonce     = 0u;
        blk->tx_count  = 1u + mp_count;
        copy_bytes(blk->prev_hash, leader->tip_hash, 32u);

        blk->txs[0].from   = 0xffffffffu;
        blk->txs[0].to     = miner_acct;
        blk->txs[0].amount = reward + fee_sum;
        blk->txs[0].fee    = 0u;
        blk->txs[0].nonce  = h;

        for (uint32_t i = 0; i < mp_count; i++) {
            blk->txs[1u + i] = mempool[i];
            total_transferred += (uint64_t)mempool[i].amount;
        }

        compute_merkle_root(blk->txs, blk->tx_count, blk->merkle_root);

        /* Proof-of-Work search */
        uint8_t hdr[80];
        serialize_header(blk, hdr);
        uint32_t nonce = 0u;
        for (;;) {
            put_u32_be(hdr + 8, nonce);
            sha256d(hdr, 80u, blk->hash);
            total_hashes++;
            if (meets_pow_target(blk->hash, SIM_POW_ZERO_BITS)) break;
            nonce++;
        }
        blk->nonce = nonce;

        /* Gossip block to every node and validate independently */
        int all_ok = 1;
        for (int n = 0; n < SIM_NODES; n++) {
            if (!validate_and_apply_block(&nodes[n], blk, miner_acct)) {
                all_ok = 0;
            }
        }
        if (all_ok) {
            blocks_accepted++;
            total_txs += (uint64_t)blk->tx_count;
            total_minted += (uint64_t)reward;
        }
    }

    /* Verify supply conservation & tip convergence across all nodes */
    int supply_ok = 1;
    int converged = 1;
    for (int n = 0; n < SIM_NODES; n++) {
        uint64_t sum = 0;
        for (int a = 0; a < SIM_ACCOUNTS; a++) sum += nodes[n].balance[a];
        if (sum != total_minted) supply_ok = 0;
        if (nodes[n].height != blocks_accepted) converged = 0;
        if (!eq_bytes(nodes[n].tip_hash, nodes[0].tip_hash, 32u)) converged = 0;
    }

    uint64_t tip = hash_prefix_u64(nodes[0].tip_hash);
    printf("Bitcoin Sim: nodes=%d blocks=%u txs=%llu minted=%llu moved=%llu hashes=%llu supply_ok=%d converged=%d tip=%llu\n",
           SIM_NODES,
           blocks_accepted,
           (unsigned long long)total_txs,
           (unsigned long long)total_minted,
           (unsigned long long)total_transferred,
           (unsigned long long)total_hashes,
           supply_ok,
           converged,
           (unsigned long long)tip);

#ifdef BTC_SIM_SELF_TIME
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (sec > 0.0) {
        fprintf(stderr, "Self-time: %.3f ms | %.0f minted/s | %.0f moved/s | %.0f tx/s | %.0f H/s\n",
                sec * 1000.0,
                (double)total_minted / sec,
                (double)total_transferred / sec,
                (double)total_txs / sec,
                (double)total_hashes / sec);
    }
#endif

    free(blk);
    free(mempool);
    free(nodes);
    return 0;
}
