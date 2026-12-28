#ifndef CF_WIN32_MSVC_SPAWN_H
#define CF_WIN32_MSVC_SPAWN_H

typedef int posix_spawn_file_actions_t;
typedef int posix_spawnattr_t;

int posix_spawn(int *pid, const char *path, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *attr, char *const *argv, char *const *envp);
int posix_spawnp(int *pid, const char *path, const posix_spawn_file_actions_t *fa,
                 const posix_spawnattr_t *attr, char *const *argv, char *const *envp);

#endif
