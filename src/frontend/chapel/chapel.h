#ifndef CF_CHAPEL_H
#define CF_CHAPEL_H

enum { CH_MAX_SETTINGS = 64 };
typedef struct {
    const char *settings[CH_MAX_SETTINGS];
    int count;
} ChapelOptions;

extern ChapelOptions chapel_options;
void chapel_compile_pipeline(const char *source, const ChapelOptions *options);

#endif
