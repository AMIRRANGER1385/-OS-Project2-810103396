#include "stages.hpp"

int run_stage1(int path_read_fd, int to_stage2_fd) {
    (void)path_read_fd;
    (void)to_stage2_fd;
    // TODO: read/validate input, detect outliers, send data to Stage 2.
    return 1;
}

int run_stage2(int from_stage1_fd, int to_stage3_fd) {
    (void)from_stage1_fd;
    (void)to_stage3_fd;
    // TODO: receive data, normalize it, send data to Stage 3.
    return 1;
}

int run_stage3(int from_stage2_fd, int to_main_fd,
               std::size_t window_size, unsigned worker_limit) {
    (void)from_stage2_fd;
    (void)to_main_fd;
    (void)window_size;
    (void)worker_limit;
    // TODO: windowing, fork worker processes, collect/reorder results.
    return 1;
}
