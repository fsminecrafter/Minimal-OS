/* What src/impl/net/tls13.c needs from the kernel, on Linux sockets, and a
 * small client around it. Host headers only: the kernel's string.h and
 * time.h clash with them. See tls13_tests.sh.
 *
 *   tls13_client PORT HOST [insecure]
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>

int close(int fd);

typedef struct { int fd; } tcp_conn_t;
typedef struct { const char* stage; int cert; } tls13_error_t;
void* tls13_connect(uint32_t, uint16_t, const char*, uint32_t, tls13_error_t*);
void* tls13_connect_insecure(uint32_t, uint16_t, const char*, uint32_t, tls13_error_t*);
int32_t tls13_send(void*, const void*, uint32_t);
int32_t tls13_recv(void*, void*, uint32_t, uint32_t);
const char* tls13_recv_error(const void*);
void tls13_close(void*);

tcp_conn_t* tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout) {
    (void)timeout;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip) };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, (struct sockaddr*)&a, sizeof a)) { close(fd); return NULL; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    tcp_conn_t* c = malloc(sizeof *c);
    c->fd = fd;
    return c;
}
int32_t tcp_send(tcp_conn_t* c, const uint8_t* p, uint32_t n, uint32_t timeout) {
    (void)timeout;
    ssize_t r = send(c->fd, p, n, MSG_NOSIGNAL);
    return r >= 0 ? (int32_t)r : errno == EAGAIN ? 0 : -1;
}
int32_t tcp_recv(tcp_conn_t* c, uint8_t* p, uint32_t n) {
    ssize_t r = recv(c->fd, p, n, 0);
    return r > 0 ? (int32_t)r : r < 0 && errno == EAGAIN ? 0 : -1;
}
void tcp_close(tcp_conn_t* c) { close(c->fd); free(c); }
void sleep(uint32_t ms) { poll(NULL, 0, (int)ms); }
uint64_t time_get_uptime_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
uint64_t clock_realtime_ns(void) { return strtoull(getenv("NOW"), NULL, 10) * 1000000000ull; }
void* alloc(size_t n) { return malloc(n); }     /* not zeroed on purpose */
void free_mem(void* p) { free(p); }
void random_bytes(void* p, size_t n) { if (getrandom(p, n, 0) != (ssize_t)n) abort(); }
void serial_write_str(const char* s) { if (getenv("VERBOSE")) fputs(s, stderr); }

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    tls13_error_t e;
    void* c = (argc > 3 ? tls13_connect_insecure : tls13_connect)
        (0x7f000001, (uint16_t)atoi(argv[1]), argv[2], 2000, &e);
    if (!c) { puts(e.stage); return 0; }
    static const char request[] = "GET / HTTP/1.0\r\n\r\n";
    if (tls13_send(c, request, sizeof request - 1) != (int32_t)sizeof request - 1) {
        puts("send failed");
        tls13_close(c);
        return 0;
    }
    char buf[700];                              /* smaller than a record */
    long total = 0;
    int32_t n;
    unsigned sum = 0;
    while ((n = tls13_recv(c, buf, sizeof buf, 2000)) > 0) {
        for (int32_t i = 0; i < n; i++) sum = sum * 31 + (unsigned char)buf[i];
        total += n;
    }
    const char* bad = tls13_recv_error(c);
    if (bad) printf("connected, then %s\n", bad);
    else if (getenv("SUM")) printf("connected, %ld bytes, sum %u\n", total, sum);
    else puts(total ? "connected" : "connected, no data");
    tls13_close(c);
    return 0;
}
