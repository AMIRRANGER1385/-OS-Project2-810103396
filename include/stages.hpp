#pragma once

#include <cstddef>

// The functions below are placeholders; implement their behavior in stages.cpp.
// IPC message format is intentionally NOT specified here.
int run_stage1(int path_read_fd, int to_stage2_fd);
int run_stage2(int from_stage1_fd, int to_stage3_fd);
int run_stage3(int from_stage2_fd, int to_main_fd,
               std::size_t window_size, unsigned worker_limit);
