#include "protocol.h"

static bool display(int index, const Config* cfg, const unsigned char* data, size_t size,
                    Reply* reply) {
    (void)index;
    (void)cfg;
    (void)reply;
    return fwrite(data, 1, size, stdout) == size && fflush(stdout) == 0;
}

int main(int argc, char** argv) { return client_run(argc, argv, ROLE_OBSERVER, display); }
