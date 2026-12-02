#include "protocol.h"
#include "signals.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAGIC 0x53490501u
#define HEADER offsetof(Packet, body)
_Static_assert(sizeof(Config) <= CHUNK && sizeof(Reply) <= CHUNK, "UDP payload too large");

long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

int net_open(const char* host, const char* port, bool server) {
    char* end;
    long number = strtol(port, &end, 10);
    struct sockaddr_in addr = {.sin_family = AF_INET};
    if (*end || number < 1 || number > 65535 || inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        fprintf(stderr, "Неверный адрес IPv4 или порт: %s %s\n", host, port);
        return -1;
    }
    addr.sin_port = htons((uint16_t)number);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int capacity = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity));
    int rc = server ? bind(fd, (struct sockaddr*)&addr, sizeof(addr))
                    : connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0) {
        perror(server ? "bind" : "connect");
        close(fd);
        return -1;
    }
    return fd;
}

bool net_send(int fd, const struct sockaddr_in* peer, Packet* p, size_t size) {
    if (size > CHUNK)
        return false;
    p->magic = MAGIC;
    return sendto(fd, p, HEADER + size, 0, (const struct sockaddr*)peer,
                  peer ? sizeof(*peer) : 0) == (ssize_t)(HEADER + size);
}

int net_receive(int fd, struct sockaddr_in* peer, Packet* p, int timeout) {
    struct pollfd pollfd = {fd, POLLIN, 0};
    if (poll(&pollfd, 1, timeout) <= 0)
        return -1;
    socklen_t len = sizeof(struct sockaddr_in);
    ssize_t n = recvfrom(fd, p, sizeof(*p), 0, (struct sockaddr*)peer, peer ? &len : NULL);
    if (n < (ssize_t)HEADER || p->magic != MAGIC)
        return -1;
    return (int)(n - HEADER);
}

static int exchange(int fd, Packet* req, size_t bytes, Packet* response) {
    long until = now_ms() + 4000;
    req->request++;
    while (!signals_stop_signal() && now_ms() < until) {
        net_send(fd, NULL, req, bytes);
        long retry = now_ms() + 100;
        long left;
        while ((left = retry - now_ms()) > 0 && !signals_stop_signal()) {
            int n = net_receive(fd, NULL, response, (int)left);
            if (n >= 0 && response->session == req->session && response->request == req->request)
                return n;
        }
    }
    return -1;
}

int client_run(int argc, char** argv, int role, Consumer consume) {
    if (argc != 3) {
        fprintf(stderr, "Использование: %s <IPv4 сервера> <порт>\n", argv[0]);
        return 1;
    }
    signals_setup();
    int fd = net_open(argv[1], argv[2], false);
    if (fd < 0)
        return 1;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    Packet req = {.type = HELLO,
                  .session = (uint32_t)(t.tv_nsec ^ getpid() ^ t.tv_sec) | 1u,
                  .role = role,
                  .index = -1};
    Packet res;
    Config cfg;
    int code = 1;
    unsigned char* buf = NULL;
    long join_until = now_ms() + LEASE_MS + 500;
    for (;;) {
        int n = exchange(fd, &req, 0, &res);
        if (n == sizeof(cfg) && res.type == WELCOME)
            break;
        if (n < 0 || res.type != BUSY || now_ms() >= join_until) {
            fputs("Сервер недоступен или нет свободного места\n", stderr);
            goto done;
        }
        usleep(100000);
    }
    memcpy(&cfg, res.body, sizeof(cfg));
    req.index = res.index;
    printf("Подключён к серверу %s:%s, место %d\n", argv[1], argv[2], req.index);
    fflush(stdout);
    uint32_t completed = 0, assembling = 0, used = 0, total = 0;
    req.type = FETCH;
    size_t outgoing = 0;
    for (;;) {
        int n = exchange(fd, &req, outgoing, &res);
        if (n < 0) {
            if (!signals_stop_signal())
                fputs("Потеряна связь с сервером\n", stderr);
            break;
        }
        if (res.type == BYE) {
            printf("%.*s\n", n, res.body);
            code = 0;
            break;
        }
        req.type = FETCH;
        outgoing = 0;
        if (res.type == IDLE || res.type == ACK) {
            usleep(5000);
        } else if (res.type == DATA) {
            if (res.generation != assembling) {
                if (!res.total || res.total > (1u << 20) || res.offset)
                    break;
                unsigned char* next = realloc(buf, res.total);
                if (!next)
                    break;
                buf = next;
                assembling = res.generation;
                total = res.total;
                used = 0;
            }
            if (res.offset != used || res.total != total || !n || (unsigned)n > total - used)
                break;
            memcpy(buf + used, res.body, (size_t)n);
            used += (unsigned)n;
            if (used == total) {
                Reply reply = {0};
                if (!consume(req.index, &cfg, buf, total, &reply))
                    break;
                completed = assembling;
                used = 0;
                if (role != ROLE_OBSERVER) {
                    req.type = RESULT;
                    memcpy(req.body, &reply, sizeof(reply));
                    outgoing = sizeof(reply);
                }
            }
        } else
            break;
        req.generation = used ? assembling : completed;
        req.offset = used;
    }
done:
    req.type = LEAVE;
    net_send(fd, NULL, &req, 0);
    free(buf);
    close(fd);
    return signals_stop_signal() ? 128 + signals_stop_signal() : code;
}
