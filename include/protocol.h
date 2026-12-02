#ifndef PROTOCOL_H
#define PROTOCOL_H
#include "world.h"
#include <netinet/in.h>
#include <stddef.h>

#define CHUNK 1024
#define MAX_SPECTATORS 64
#define LEASE_MS 1800

typedef enum { HELLO = 1, FETCH, RESULT, LEAVE, WELCOME, BUSY, IDLE, DATA, ACK, BYE } Message;
typedef enum { ROLE_OBSERVER = ACTOR_ALIEN + 1 } ObserverRole;
typedef struct {
    uint32_t magic, type, session, request, generation, offset, total;
    int32_t index, role;
    unsigned char body[CHUNK];
} Packet;

typedef struct {
    Command command;
    int tick;
    Formation formation;
    Cannon cannon;
    int aliens_alive, shot_count;
} SnapshotHeader;

#define SNAPSHOT_CAP                                                                               \
    (sizeof(SnapshotHeader) + sizeof(Alien) * MAX_ALIENS + sizeof(Projectile) * MAX_SHOTS +        \
     MAX_CELLS)
typedef struct {
    Stats stats;
    union {
        Formation formation;
        Cannon cannon;
        Alien alien;
    } state;
    int event_count;
    Event events[2];
} Reply;

int net_open(const char* host, const char* port, bool server);
long now_ms(void);
bool net_send(int fd, const struct sockaddr_in* peer, Packet* packet, size_t size);
int net_receive(int fd, struct sockaddr_in* peer, Packet* packet, int timeout);
typedef bool (*Consumer)(int index, const Config* cfg, const unsigned char* data, size_t size,
                         Reply* reply);
int client_run(int argc, char** argv, int role, Consumer consume);
#endif
