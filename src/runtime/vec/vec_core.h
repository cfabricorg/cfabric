#ifndef CF_RT_VEC_CORE_H
#define CF_RT_VEC_CORE_H
typedef struct CfRtVec {
    uint64_t *items;
    uint64_t len;
    uint64_t cap;
} CfRtVec;

#endif
