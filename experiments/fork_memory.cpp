// Experiment 1: memory after fork().
// The child changes a variable; what does the parent see?
// Prediction (written BEFORE running): the parent still sees 10, because fork()
// gives the child a private (copy-on-write) copy of the address space.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <vector>

int main() {
    int x = 10;
    std::vector<int> v = {1, 2, 3};
    std::printf("before fork : x=%d v[0]=%d (&x=%p)\n", x, v[0], static_cast<void*>(&x));
    std::fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        x = 99;
        v[0] = 42;
        std::printf("child       : x=%d v[0]=%d (&x=%p)\n", x, v[0], static_cast<void*>(&x));
        std::fflush(stdout);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    std::printf("parent after: x=%d v[0]=%d (&x=%p)\n", x, v[0], static_cast<void*>(&x));
    return 0;
}
