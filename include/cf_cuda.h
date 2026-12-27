#ifndef CF_CUDA_H
#define CF_CUDA_H

/* CFabric CUDA device intrinsics. Launch one-dimensional blocks and grids. */
extern unsigned long long __cf_tid(void);
extern unsigned cf_cuda_thread(void);
extern unsigned cf_cuda_block(void);
extern unsigned cf_cuda_block_size(void);
extern unsigned cf_cuda_grid_size(void);
extern unsigned cf_cuda_lane(void);
extern void cf_cuda_barrier(void);
/* One 16 KiB scratch area per block. All threads must reach each barrier. */
extern void *cf_cuda_shared(void);
/* All 32 lanes must participate in each shuffle or reduction. */
extern float cf_cuda_shuffle_down(float value, unsigned delta);
extern float cf_cuda_shuffle_xor(float value, unsigned mask);
extern float cf_cuda_warp_sum(float value);
extern float cf_cuda_warp_max(float value);
extern float cf_cuda_rsqrt(float value);
extern float cf_cuda_exp2(float value);
extern float cf_cuda_log2(float value);
extern float cf_cuda_atomic_add(float *address, float value);

#endif
