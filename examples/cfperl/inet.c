/* POSIX adapter for iosocketinet.pm. Keep sockaddr and output buffers in C. */
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int endpoint(int port, int backlog) {
    if (port < 0 || port > 65535 || (!backlog && !port)) return -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr *sa = (struct sockaddr *)&addr;
    if (backlog) {
        if (!bind(fd, sa, sizeof(addr)) && !listen(fd, backlog)) return fd;
    } else if (!connect(fd, sa, sizeof(addr))) return fd;
    close(fd);
    return -1;
}

int tcp_listen(int port, int backlog) { return endpoint(port, backlog); }
int tcp_connect(int port) { return endpoint(port, 0); }
int tcp_accept(int fd) { return accept(fd, NULL, NULL); }
int tcp_close(int fd) { return close(fd); }

int tcp_port(int fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &len)) return -1;
    return ntohs(addr.sin_port);
}

int tcp_send(int fd, const char *text) {
    return (int)send(fd, text, strlen(text), 0);
}

/* The caller copies the returned text before the next call. */
const char *tcp_line(int fd) {
    static char line[1024];
    size_t n = 0;
    while (n < sizeof(line) - 1) {
        ssize_t got = recv(fd, line + n, 1, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return NULL;
        if (line[n++] == '\n') {
            line[n] = 0;
            return line;
        }
    }
    return NULL;
}
