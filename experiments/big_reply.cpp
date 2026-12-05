// Experiment 3: a large reply and the order "waitpid vs. read".
// A child writes 1 MiB (far more than the 64 KiB pipe capacity) and exits.
// Variant A: parent calls waitpid() first, reads later.
// Variant B: parent drains the pipe first, then calls waitpid().
// Prediction: A deadlocks (child blocks in write(), parent blocks in waitpid());
// B works. A uses a 1.5 s watchdog so that this program itself never hangs.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <vector>

static const size_t kBytes = 1u << 20;

static void child_writes(int wfd) {
    std::vector<char> data(kBytes, 'x');
    size_t done = 0;
    while (done < data.size()) {
        ssize_t w = write(wfd, data.data() + done, data.size() - done);
        if (w <= 0) _exit(1);
        done += static_cast<size_t>(w);
    }
    _exit(0);
}

static size_t drain(int fd) {
    char buf[4096];
    size_t total = 0;
    for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) total += static_cast<size_t>(n);
    return total;
}

int main() {
    // ---- Variant A: waitpid BEFORE reading
    {
        int fds[2];
        if (pipe(fds) != 0) return 1;
        pid_t pid = fork();
        if (pid == 0) { close(fds[0]); child_writes(fds[1]); }
        close(fds[1]);
        bool exited = false;
        for (int i = 0; i < 30 && !exited; ++i) {
            int st;
            if (waitpid(pid, &st, WNOHANG) == pid) exited = true;
            else usleep(50000);
        }
        if (exited) std::printf("A (waitpid first): child exited\n");
        else std::printf("A (waitpid first): DEADLOCK after 1.5 s - child is stuck in write(); waitpid would wait forever\n");
        size_t got = drain(fds[0]);                 // recovery so that the experiment can finish
        if (!exited) waitpid(pid, nullptr, 0);
        close(fds[0]);
        std::printf("A: recovered by draining, %zu bytes\n", got);
    }
    // ---- Variant B: read until EOF, THEN waitpid
    {
        int fds[2];
        if (pipe(fds) != 0) return 1;
        pid_t pid = fork();
        if (pid == 0) { close(fds[0]); child_writes(fds[1]); }
        close(fds[1]);
        size_t got = drain(fds[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        close(fds[0]);
        std::printf("B (read first)   : %zu bytes, child exit status %d\n", got, WEXITSTATUS(st));
    }
    return 0;
}
