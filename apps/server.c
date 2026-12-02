#include "field.h"
#include "protocol.h"
#include "signals.h"
#include "spectators.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    struct sockaddr_in addr;
    uint32_t session;
    long seen;
    bool replied;
    Reply reply;
    char* frame;
    size_t frame_size;
    uint32_t frame_id;
} Peer;

static World world;
static Peer peers[MAX_ACTORS + MAX_SPECTATORS];
static int fd;
static uint32_t phase, frame_id;
static bool active_phase;
static unsigned char snapshot[SNAPSHOT_CAP];
static size_t snapshot_size, frame_size;
static char* frame;
static char result[256];

static void release(int i) {
    if (i < world.actor_count && world.actors[i].running) {
        char name[64];
        actor_name(&world, i, name, sizeof(name));
        printf("Отключился клиент «%s», место %d свободно\n", name, i);
    }
    free(peers[i].frame);
    peers[i].frame = NULL;
    peers[i].session = 0;
}

static void register_peer(Packet p, struct sockaddr_in addr, int count) {
    int i;
    int free_slot = -1;
    for (i = 0; i < count; i++) {
        Peer* peer = &peers[i];
        if (peer->session == p.session && peer->addr.sin_port == addr.sin_port &&
            peer->addr.sin_addr.s_addr == addr.sin_addr.s_addr)
            break;
        int role = i < world.actor_count ? (int)world.actors[i].kind : ROLE_OBSERVER;
        if (free_slot < 0 && !peer->session && role == p.role &&
            (i >= world.actor_count || world.actors[i].running))
            free_slot = i;
    }
    if (i == count) {
        if (free_slot < 0 || result[0]) {
            p.type = BUSY;
            net_send(fd, &addr, &p, 0);
            return;
        }
        i = free_slot;
        peers[i].addr = addr;
        peers[i].session = p.session;
        if (i < world.actor_count)
            world.actors[i].connections++;
        printf("Подключён %s, место %d\n",
               i < world.actor_count ? actor_kind_name(world.actors[i].kind) : "наблюдатель", i);
    }
    peers[i].seen = now_ms();
    p.index = i;
    p.type = WELCOME;
    memcpy(p.body, &world.cfg, sizeof(world.cfg));
    net_send(fd, &addr, &p, sizeof(world.cfg));
    return;
}

static void service(int timeout) {
    int count = world.actor_count + MAX_SPECTATORS;
    long now = now_ms();
    for (int i = 0; i < count; i++) {
        if (peers[i].session && now - peers[i].seen > LEASE_MS)
            release(i);
    }
    struct sockaddr_in addr;
    Packet p;
    int n = net_receive(fd, &addr, &p, timeout);
    if (n < 0 || !p.session)
        return;
    int i = p.index;
    if (p.type == HELLO) {
        register_peer(p, addr, count);
        return;
    }
    if (i < 0 || i >= count)
        return;
    Peer* peer = &peers[i];
    if (peer->session != p.session || peer->addr.sin_port != addr.sin_port ||
        peer->addr.sin_addr.s_addr != addr.sin_addr.s_addr)
        return;
    peer->seen = now_ms();
    if (p.type == LEAVE) {
        release(i);
        return;
    }
    bool viewer = i >= world.actor_count;
    uint32_t current = viewer ? frame_id : phase;
    size_t size = viewer ? frame_size : snapshot_size;
    const void* data = viewer ? (const void*)frame : snapshot;
    bool available = viewer ? frame != NULL : active_phase && !peer->replied;
    // Закрепляем кадр до получения последнего фрагмента медленным наблюдателем.
    if (viewer && p.type == FETCH && frame && (p.generation != frame_id || p.offset)) {
        if (!peer->frame || (!p.offset && p.generation == peer->frame_id)) {
            free(peer->frame);
            peer->frame = strdup(frame);
            if (!peer->frame)
                return;
            peer->frame_size = frame_size;
            peer->frame_id = frame_id;
        }
        data = peer->frame;
        size = peer->frame_size;
        current = peer->frame_id;
    }
    size_t bytes = 0;
    if (result[0] && (!viewer || !available || (p.generation == current && !p.offset))) {
        bytes = strlen(result);
        memcpy(p.body, result, bytes);
        p.type = BYE;
    } else if (!viewer && !world.actors[i].running) {
        const char* end = "Участник завершил игру";
        bytes = strlen(end);
        memcpy(p.body, end, bytes);
        p.type = BYE;
    } else if (!viewer && p.type == RESULT && n == sizeof(Reply)) {
        // Повтор результата подтверждается без повторного применения.
        if (active_phase && p.generation == phase && !peer->replied) {
            memcpy(&peer->reply, p.body, sizeof(Reply));
            peer->replied = true;
        }
        p.type = ACK;
    } else if (p.type == FETCH && available && (p.generation != current || p.offset)) {
        if (p.generation != current)
            p.offset = 0;
        if (p.offset >= size)
            return;
        bytes = size - p.offset;
        if (bytes > CHUNK)
            bytes = CHUNK;
        memcpy(p.body, (const unsigned char*)data + p.offset, bytes);
        p.total = (uint32_t)size;
        p.generation = current;
        p.type = DATA;
    } else {
        p.type = IDLE;
    }
    net_send(fd, &addr, &p, bytes);
}

static void server_wait(void* ctx, World* w, int ms) {
    (void)ctx;
    (void)w;
    long deadline = now_ms() + ms;
    do {
        long left = deadline - now_ms();
        service(left > 50 ? 50 : left > 0 ? (int)left : 0);
    } while (!signals_stop_signal() && now_ms() < deadline);
}
static size_t build_snapshot(Command command) {
    SnapshotHeader header = {.command = command, .tick = world.tick};
    header.formation = world.formation;
    header.cannon = world.cannon;
    header.aliens_alive = world.aliens_alive;
    header.shot_count = world.shot_count;
    size_t size = 0;
    memcpy(snapshot + size, &header, sizeof(header));
    size += sizeof(header);
    memcpy(snapshot + size, world.aliens, sizeof(Alien) * (size_t)world.alien_count);
    size += sizeof(Alien) * (size_t)world.alien_count;
    memcpy(snapshot + size, world.shots, sizeof(Projectile) * (size_t)world.shot_count);
    size += sizeof(Projectile) * (size_t)world.shot_count;
    memcpy(snapshot + size, world.shields, (size_t)(world.width * world.height));
    size += (size_t)(world.width * world.height);
    return size;
}

void apply_reply(int index, const Reply* reply) {
    ActorSlot* slot = &world.actors[index];
    switch (slot->kind) {
    case ACTOR_FORMATION:
        world.formation = reply->state.formation;
        break;
    case ACTOR_CANNON:
        world.cannon = reply->state.cannon;
        break;
    case ACTOR_ALIEN:
        world.aliens[slot->alien_index] = reply->state.alien;
        break;
    }
    stats_add(&world.stats, &reply->stats);
    for (int j = 0; j < reply->event_count && j < 2; j++)
        events_append(&world.events, &reply->events[j]);
    slot->phases++;
}

static bool server_run_phase(void* ctx, World* w, Command command) {
    (void)ctx;
    phase++;
    snapshot_size = build_snapshot(command);
    active_phase = true;
    for (int i = 0; i < w->actor_count; i++)
        peers[i].replied = false;
    for (;;) {
        int i = 0;
        while (i < w->actor_count && (!w->actors[i].running || peers[i].replied))
            i++;
        if (i == w->actor_count)
            break;
        if (signals_stop_signal()) {
            active_phase = false;
            return false;
        }
        service(50);
    }
    active_phase = false;
    for (int i = 0; i < w->actor_count; i++)
        if (w->actors[i].running)
            apply_reply(i, &peers[i].reply);
    return true;
}

static void server_stop_actor(void* ctx, World* w, int i) {
    (void)ctx;
    w->actors[i].running = false;
    w->actors[i].stop_tick = w->tick;
    w->actors_running--;
}

static void server_publish(void* ctx, World* w) {
    (void)ctx;
    free(frame);
    frame = spectator_frame(w, &frame_size);
    if (!frame) {
        perror("spectator_frame");
        exit(EXIT_FAILURE);
    }
    frame_id++;
    printf("Поле обновлено: такт %d, счёт %d, пришельцев %d\n", w->tick, w->score, w->aliens_alive);
    for (int i = 0; i < w->events.count; i++)
        if (w->events.items[i].source == EVENT_SOURCE_FIELD)
            puts(w->events.items[i].text);
}
const char* outcome_line(Outcome outcome) {
    switch (outcome) {
    case OUTCOME_VICTORY:
        return "победа — все пришельцы уничтожены";
    case OUTCOME_CANNON_DESTROYED:
        return "поражение — пушка уничтожена";
    case OUTCOME_INVASION:
        return "поражение — пришельцы достигли нижней границы";
    case OUTCOME_TIMEOUT:
        return "исчерпано предельное число тактов";
    case OUTCOME_INTERRUPTED:
        return "игра прервана (SIGINT)";
    case OUTCOME_TERMINATED:
        return "игра остановлена сигналом (SIGTERM или SIGHUP)";
    case OUTCOME_DISCONNECTED:
        return "обрыв связи с участником";
    case OUTCOME_RUNNING:
        break;
    }
    return "игра не завершена";
}

int main(int argc, char** argv) {
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        config_print_usage(argv[0]);
        return EXIT_SUCCESS;
    }
    if (argc < 3) {
        fprintf(stderr, "Использование: %s <IP> <порт> [параметры]; справка: %s --help\n", argv[0],
                argv[0]);
        return EXIT_FAILURE;
    }
    const char* host = argv[1];
    const char* port = argv[2];
    argv[2] = argv[0];
    Config cfg;
    config_set_defaults(&cfg);
    switch (config_parse(&cfg, argc - 2, argv + 2)) {
    case CONFIG_HELP:
        config_print_usage(argv[0]);
        return EXIT_SUCCESS;
    case CONFIG_ERROR:
        fprintf(stderr, "Справка: %s --help\n", argv[0]);
        return EXIT_FAILURE;
    case CONFIG_OK:
        break;
    }

    signals_setup();
    setvbuf(stdout, NULL, _IOLBF, 0);
    world_init(&world, &cfg);
    for (int i = 0; i < world.actor_count; i++)
        world.actors[i].running = true;
    world.actors_running = world.actor_count;
    fd = net_open(host, port, true);
    if (fd < 0)
        return EXIT_FAILURE;
    printf("Сервер UDP слушает %s:%s\n", host, port);
    config_print(&cfg, stdout);
    printf("Ожидание строя, пушки и %d пришельцев\n", world.alien_count);
    for (;;) {
        int i = 0;
        while (i < world.actor_count && peers[i].session)
            i++;
        if (i == world.actor_count || signals_stop_signal())
            break;
        service(50);
    }
    if (!signals_stop_signal()) {
        clock_gettime(CLOCK_MONOTONIC, &world.started_at);
        Backend backend = {NULL, server_run_phase, server_stop_actor, server_publish, server_wait};
        field_run(&world, &backend);
    } else {
        world.outcome = signals_stop_signal() == SIGINT ? OUTCOME_INTERRUPTED : OUTCOME_TERMINATED;
    }
    snprintf(result, sizeof(result), "Игра завершена на такте %d: %s, счёт %d", world.tick,
             outcome_line(world.outcome), world.score);
    puts(result);
    long until = now_ms() + 3000;
    while (now_ms() < until) {
        int count = world.actor_count + MAX_SPECTATORS;
        int i = 0;
        while (i < count && !peers[i].session)
            i++;
        if (i == count)
            break;
        service(50);
    }
    for (int i = world.actor_count; i < world.actor_count + MAX_SPECTATORS; i++)
        free(peers[i].frame);
    free(frame);
    close(fd);
    return outcome_exit_code(world.outcome);
}
