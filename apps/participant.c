#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../include/protocol.h"
#include "../include/signals.h"
#include "../include/world.h"

#ifndef ROLE
#error "ROLE не задан"
#endif

static World local;
static int last_hp = -1;

const char* step_text(int dx) { return dx < 0 ? "влево" : dx > 0 ? "вправо" : "на месте"; }

void report_plan(int index) {
    const ActorSlot* slot = &local.actors[index];
    if (slot->kind == ACTOR_FORMATION) {
        const Formation* formation = &local.formation;
        if (formation->dy != 0) {
            printf("Такт %d: пришельцев в строю %d, строй у границы — решение: спуститься и "
                   "развернуться\n",
                   local.tick, local.aliens_alive);
        } else if (formation->dx != 0) {
            printf("Такт %d: пришельцев в строю %d — решение: сдвиг %s на %d\n", local.tick,
                   local.aliens_alive, formation->dx > 0 ? "вправо" : "влево",
                   formation->dx > 0 ? formation->dx : -formation->dx);
        } else {
            printf("Такт %d: пришельцев в строю %d — решение: стоять (ход через %d такт(ов))\n",
                   local.tick, local.aliens_alive, formation->ticks_until_move - 1);
        }
    } else if (slot->kind == ACTOR_CANNON) {
        const Cannon* cannon = &local.cannon;
        printf("Такт %d: пушка в столбце %d, жизней %d, снарядов %d, пришельцев %d, снарядов в "
               "полёте %d — решение: %s, стрелять: %s\n",
               local.tick, cannon->x, cannon->lives, cannon->ammo, local.aliens_alive,
               local.shot_count, step_text(cannon->dx), cannon->wants_fire ? "да" : "нет");
    } else {
        const Alien* alien = &local.aliens[slot->alien_index];
        if (last_hp >= 0 && alien->hp < last_hp) {
            printf("Такт %d: получено попадание, осталось прочности %d\n", local.tick, alien->hp);
        }
        last_hp = alien->hp;
        if (alien->wants_fire) {
            printf("Такт %d: позиция (%d,%d) — решение: стрелять\n", local.tick, alien->x,
                   alien->y);
        }
    }
}

void report_move(int index) {
    const ActorSlot* slot = &local.actors[index];
    if (slot->kind == ACTOR_CANNON && local.cannon.fired) {
        printf("Такт %d: выстрел из столбца %d, осталось снарядов %d\n", local.tick, local.cannon.x,
               local.cannon.ammo);
    } else if (slot->kind == ACTOR_ALIEN && local.aliens[slot->alien_index].fired) {
        const Alien* alien = &local.aliens[slot->alien_index];
        printf("Такт %d: выстрел из (%d,%d)\n", local.tick, alien->x, alien->y + 1);
    }
}

static bool play(int index, const Config* cfg, const unsigned char* data, size_t size,
                 Reply* reply) {
    static bool initialized;
    if (!initialized) {
        world_init(&local, cfg);
        initialized = true;
    }
    SnapshotHeader h;
    if (size < sizeof(h) || index < 0 || index >= local.actor_count)
        return false;
    memcpy(&h, data, sizeof(h));
    size_t aliens = sizeof(Alien) * (size_t)local.alien_count;
    size_t cells = (size_t)(local.width * local.height);
    if (h.shot_count < 0 || h.shot_count > MAX_SHOTS)
        return false;
    size_t shots = sizeof(Projectile) * (size_t)h.shot_count;
    if (size != sizeof(h) + aliens + shots + cells)
        return false;
    data += sizeof(h);
    memcpy(local.aliens, data, aliens);
    memcpy(local.shots, data + aliens, shots);
    memcpy(local.shields, data + aliens + shots, cells);
    local.tick = h.tick;
    local.formation = h.formation;
    local.cannon = h.cannon;
    local.aliens_alive = h.aliens_alive;
    local.shot_count = h.shot_count;
    events_clear(&local.events);
    memset(&local.stats, 0, sizeof(local.stats));
    actor_do(&local, index, h.command);
    if (h.command == COMMAND_PLAN)
        report_plan(index);
    else
        report_move(index);
    reply->stats = local.stats;
    for (int i = 0; i < local.events.count && i < 2; i++) {
        reply->events[reply->event_count++] = local.events.items[i];
        puts(local.events.items[i].text);
    }
    switch (local.actors[index].kind) {
    case ACTOR_FORMATION:
        reply->state.formation = local.formation;
        break;
    case ACTOR_CANNON:
        reply->state.cannon = local.cannon;
        break;
    case ACTOR_ALIEN:
        reply->state.alien = local.aliens[local.actors[index].alien_index];
        break;
    }
    fflush(stdout);
    return true;
}

int main(int argc, char** argv) { return client_run(argc, argv, ROLE, play); }
