#ifndef CF_CUDA_H
#define CF_CUDA_H

/* Use one-dimensional blocks. __cf_tid and the original block and grid
 * intrinsics address X within a slice of a caller-managed CUDA grid. */
extern unsigned long long __cf_tid(void);
extern unsigned cf_cuda_thread(void);
extern unsigned cf_cuda_block(void);
#define CF_CUDA_HAS_GRID_YZ 1
extern unsigned cf_cuda_block_y(void);
extern unsigned cf_cuda_block_z(void);
extern unsigned cf_cuda_block_size(void);
extern unsigned cf_cuda_grid_size(void);
extern unsigned cf_cuda_lane(void);
extern void cf_cuda_barrier(void);
/* One 16-byte-aligned scratch area per block. All calls alias its base.
 * The largest constant byte count (1..16384) sets its size. The unsized
 * form requests 16 KiB. All threads must reach each barrier. */
extern void *cf_cuda_shared(void);
#define CF_CUDA_HAS_SHARED_BYTES 1
extern void *cf_cuda_shared_bytes(unsigned long long bytes);
/* All 32 lanes must participate in each shuffle or reduction. */
extern float cf_cuda_shuffle_down(float value, unsigned delta);
extern float cf_cuda_shuffle_xor(float value, unsigned mask);
extern float cf_cuda_shuffle_index(float value, unsigned lane);
extern unsigned cf_cuda_ballot(int predicate);
extern unsigned cf_cuda_warp_min_u32(unsigned value); /* sm_80 or later */
extern float cf_cuda_warp_sum(float value);
extern float cf_cuda_warp_max(float value);
extern float cf_cuda_rsqrt(float value);
extern float cf_cuda_exp2(float value);
extern float cf_cuda_log2(float value);
extern float cf_cuda_atomic_add(float *address, float value);

/* Read one aligned 32-bit global word with the PTX streaming cache hint. */
#define CF_CUDA_HAS_LOAD_STREAM_U32 1
extern unsigned cf_cuda_load_stream_u32(const unsigned *p);

/* Read exactly two FP32 elements at an 8-byte aligned global address.
 * Low bits contain x[0]. Reinterpret individual lanes without conversion. */
extern unsigned long long cf_cuda_load_f32x2(const float *x);
extern float cf_cuda_uint_as_float(unsigned bits);
/* Store two FP32 elements in order at an 8-byte aligned global address. */
#define CF_CUDA_HAS_STORE_F32X2 1
extern void cf_cuda_store_f32x2(float *x, float lo, float hi);

/* Storage is raw IEEE half or bfloat16. Pack puts lo in bits 0..15. */
extern unsigned short cf_cuda_to_f16(float x);
extern unsigned short cf_cuda_to_bf16(float x);
/* Low nibble first. Expand four signed E2M1 codes to four packed IEEE
 * binary16 values, including negative zero, without a memory lookup. */
extern unsigned long long cf_cuda_unpack_e2m1x4(unsigned short codes);
/* Architecture-specific Blackwell PTX. Scale all four values by one
 * nonnegative E4M3 block scale. Returns four packed binary16 weights. */
extern unsigned long long cf_cuda_scaled_e2m1x4(unsigned short codes, unsigned char scale);
/* Decode a signed E4M3 byte to FP32 on an explicit Blackwell target.
 * Both 0x7f and 0xff are NaNs. Negative zero keeps its sign. */
extern float cf_cuda_from_e4m3(unsigned char x);
extern float cf_cuda_from_f16(unsigned short x);
extern float cf_cuda_from_bf16(unsigned short x);
extern unsigned cf_cuda_pack_f16(float lo, float hi);
extern unsigned cf_cuda_pack_bf16(float lo, float hi);
/* Lane-wise binary16 arithmetic on packed pairs. Each operation rounds
 * independently to nearest-even, with subnormals preserved. */
#define CF_CUDA_HAS_F16X2 1
extern unsigned cf_cuda_sub_f16x2(unsigned a, unsigned b);
extern unsigned cf_cuda_mul_f16x2(unsigned a, unsigned b);

/* Warp-wide m16n8k16 row.col. Each lane owns four 16-byte-aligned
 * accumulator elements and supplies A and B pairs in PTX fragment order. */
extern void cf_cuda_mma_f16(float *acc, unsigned long long a01,
                            unsigned long long a23, unsigned long long b01);
extern void cf_cuda_mma_bf16(float *acc, unsigned long long a01,
                             unsigned long long a23, unsigned long long b01);

/* One register-only four-float accumulator per lane per device function.
 * Zero, issue one or more warp products, then read elements 0..3. Keep the
 * entire sequence in one function. A new zero discards the previous tile. */
extern void cf_cuda_mma_zero(void);
extern void cf_cuda_mma_accum_bf16(unsigned long long a01, unsigned long long a23,
                                   unsigned long long b01);
extern void cf_cuda_mma_accum_f16(unsigned long long a01, unsigned long long a23,
                                  unsigned long long b01);
extern float cf_cuda_mma_read(unsigned index);

/* Independent register fragments, numbered with compile-time constants.
 * Slot zero is the implicit accumulator of the original operations. */
#define CF_CUDA_MMA_SLOTS 16
extern void cf_cuda_mma_zero_at(unsigned slot);
extern void cf_cuda_mma_accum_f16_at(unsigned slot, unsigned long long a01,
                                     unsigned long long a23, unsigned long long b01);
extern void cf_cuda_mma_accum_bf16_at(unsigned slot, unsigned long long a01,
                                      unsigned long long a23, unsigned long long b01);
extern float cf_cuda_mma_read_at(unsigned slot, unsigned index);

#endif
