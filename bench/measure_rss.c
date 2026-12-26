/* Launch one command and write its elapsed seconds, peak RSS in MiB,
 * and user and system CPU seconds (summed across the child's threads).
 * A small parent matters on Linux, where a child can inherit the Python
 * benchmark runner's resident size as its initial high-water mark. */
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>

extern char **environ;

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    struct timespec start, end;
    struct rusage usage;
    pid_t pid;
    int status;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int err = posix_spawnp(&pid, argv[2], NULL, NULL, argv + 2, environ);
    if (err) {
        errno = err;
        perror(argv[2]);
        return 2;
    }
    while (wait4(pid, &status, 0, &usage) < 0) {
        if (errno == EINTR) continue;
        perror("wait4");
        return 2;
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = end.tv_sec - start.tv_sec + (end.tv_nsec - start.tv_nsec) * 1e-9;
    double mib = usage.ru_maxrss / 1024.0;
#ifdef __APPLE__
    mib /= 1024.0;
#endif
    FILE *metrics = fopen(argv[1], "w");
    if (!metrics) {
        perror(argv[1]);
        return 2;
    }
    double user = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec * 1e-6;
    double system = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec * 1e-6;
    fprintf(metrics, "%.9f %.9f %.9f %.9f\n", seconds, mib, user, system);
    if (fclose(metrics)) return 2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
