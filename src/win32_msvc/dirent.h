#ifndef CF_WIN32_MSVC_DIRENT_H
#define CF_WIN32_MSVC_DIRENT_H

struct dirent {
    char d_name[260];
};

typedef struct DIR DIR;

DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);
void rewinddir(DIR *d);

#endif
