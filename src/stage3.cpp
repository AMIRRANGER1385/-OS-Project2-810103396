// Stage 3 -- placeholder, implemented in the next commit.
#include <unistd.h>

#include <cstdio>

#include "stages.hpp"

int run_stage3(int from_stage2_fd, int to_main_fd, std::size_t window_size, unsigned worker_limit) {
    (void)window_size;
    (void)worker_limit;
    std::fprintf(stderr, "stage3: not implemented yet\n");
    ::close(from_stage2_fd);
    ::close(to_main_fd);
    return 1;
}
