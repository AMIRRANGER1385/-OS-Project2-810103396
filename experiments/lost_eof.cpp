// Experiment 2: the lost EOF.
// A reader sees EOF only when EVERY copy of the write end is closed.
// Scenario "ok"  : the reader closes its inherited copy of the write end.
// Scenario "leak": the reader forgets that copy (the classic fork bug).
// Prediction: "ok" ends right after the writer closes; "leak" never gets EOF
// (read() blocks forever) -- here a 1.5 s watchdog reports and kills it.
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

static bool run(bool leak) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    std::fflush(stdout);                            // else the child would inherit (and re-print) buffered output
    pid_t pid = fork();
    if (pid == 0) {
        if (!leak) close(fds[1]);                   // correct: drop the inherited write end
        char buf[64];
        for (;;) {
            ssize_t n = read(fds[0], buf, sizeof buf);
            if (n > 0) { std::printf("  reader got %zd bytes\n", n); std::fflush(stdout); continue; }
            if (n == 0) { std::printf("  reader got EOF\n"); std::fflush(stdout); _exit(0); }
            _exit(1);
        }
    }
    close(fds[0]);
    if (write(fds[1], "hello", 5) != 5) return false;
    close(fds[1]);                                  // the writer is done: its own copy is closed
    for (int i = 0; i < 30; ++i) {                  // watchdog: 30 x 50 ms
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) { std::printf("  reader finished normally\n"); return true; }
        usleep(50000);
    }
    std::printf("  HANG: EOF never arrived (an extra write end is still open) -> killing reader\n");
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return false;
}

int main() {
    std::printf("scenario ok:\n");   run(false);
    std::printf("scenario leak:\n"); run(true);
    return 0;
}
