#ifndef CF_WIN32_MSVC_UNISTD_H
#define CF_WIN32_MSVC_UNISTD_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <io.h>
#include <direct.h>
#include <process.h>

#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN 84
#endif

int pipe(int fds[2]);
pid_t setsid(void);
int openat(int fd, const char *path, int flags, ...);
ssize_t getline(char **lineptr, size_t *n, FILE *stream);
char *realpath(const char *path, char *resolved);
pid_t fork(void);
unsigned int alarm(unsigned int seconds);
long sysconf(int name);
int getopt(int argc, char *const *argv, const char *opts);
int mkstemp(char *tmpl);
int mkstemps(char *tmpl, int suffixlen);
char *mkdtemp(char *tmpl);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
int vdprintf(int fd, const char *fmt, va_list ap);
int kill(int pid, int sig);
struct tm;
struct tm *gmtime_r(const time_t *timep, struct tm *result);
int lstat(const char *path, struct stat *st);

extern char *optarg;
extern int optind;

#endif
