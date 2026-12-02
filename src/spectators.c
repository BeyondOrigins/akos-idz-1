#include "spectators.h"
#include "render.h"
#include <stdlib.h>

char* spectator_frame(const World* world, size_t* size) {
    char* frame = NULL;
    size_t length = 0;
    FILE* stream = open_memstream(&frame, &length);
    if (!stream) {
        return NULL;
    }
    render_field(stream, world);
    fprintf(stream,
            "Пушка: x=%d, жизни %d, боезапас %d. Строй: %s, пришельцев %d. "
            "Снарядов в полёте: %d\n",
            world->cannon.x, world->cannon.lives, world->cannon.ammo,
            world->formation.dir > 0 ? "вправо" : "влево", world->aliens_alive, world->shot_count);
    if (fclose(stream) != 0) {
        free(frame);
        return NULL;
    }
    *size = length;
    return frame;
}
