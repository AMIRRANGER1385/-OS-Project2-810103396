// main process: builds the pipes, forks the three stages, collects the ordered
// results and publishes output.txt atomically.
//
// Process tree                          Pipes (all created BEFORE the first fork)
//   main                                  main    --path-->  Stage 1
//    +-- Stage 1  outlier detection       Stage 1 --array+mask--> Stage 2
//    +-- Stage 2  normalisation           Stage 2 --array+mask--> Stage 3
//    +-- Stage 3  windows + workers       Stage 3 --row results--> main
//          +-- one worker per window      (workers use private pipes to Stage 3)
//
// main never opens or parses the input file; it only sends the PATH to Stage 1.
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cli.hpp"
#include "protocol.hpp"
#include "stages.hpp"

namespace {

constexpr const char* kOutputName = "output.txt";

struct PipePair {
    int r = -1;  // read end
    int w = -1;  // write end
};

struct Pipes {
    PipePair path;  // main    -> Stage 1
    PipePair s12;   // Stage 1 -> Stage 2
    PipePair s23;   // Stage 2 -> Stage 3
    PipePair s3m;   // Stage 3 -> main
};

bool make_pipe(PipePair& p) {
    int f[2];
    if (::pipe(f) != 0) return false;
    p.r = f[0];
    p.w = f[1];
    return true;
}

void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

// closes every pipe end except the (up to) two the caller still needs
void close_all_except(Pipes& p, int keep_a, int keep_b) {
    int* all[8] = {&p.path.r, &p.path.w, &p.s12.r, &p.s12.w, &p.s23.r, &p.s23.w, &p.s3m.r, &p.s3m.w};
    for (int* fd : all)
        if (*fd != keep_a && *fd != keep_b) close_fd(*fd);
}

std::string errno_text(const std::string& what) { return what + ": " + std::strerror(errno); }

// FD table of every stage: it keeps exactly TWO descriptors, nothing else.
//   Stage 1: path.r (read the path)          , s12.w (write arrays)
//   Stage 2: s12.r  (read arrays)            , s23.w (write arrays)
//   Stage 3: s23.r  (read arrays)            , s3m.w (write row results)
pid_t spawn_stage(int which, Pipes& p, const cli::Config& cfg) {
    pid_t pid = ::fork();
    if (pid != 0) return pid;  // parent (or fork failure: -1)

    int in = -1, out = -1;
    switch (which) {
        case 1: in = p.path.r; out = p.s12.w; break;
        case 2: in = p.s12.r;  out = p.s23.w; break;
        default: in = p.s23.r; out = p.s3m.w; break;
    }
    close_all_except(p, in, out);
    int rc = 1;
    if (which == 1) rc = run_stage1(in, out);
    else if (which == 2) rc = run_stage2(in, out);
    else rc = run_stage3(in, out, cfg.window, cfg.workers);
    ::_exit(rc == 0 ? 0 : 1);  // never return into main(): no atexit handlers / stdio flush in the child
}

// waits for one child, retrying on EINTR; true iff it exited with status 0
bool reap_ok(pid_t pid, const char* name) {
    if (pid <= 0) return true;
    int status = 0;
    for (;;) {
        pid_t r = ::waitpid(pid, &status, 0);
        if (r == pid) break;
        if (r < 0 && errno == EINTR) continue;
        std::fprintf(stderr, "error: waitpid(%s) failed: %s\n", name, std::strerror(errno));
        return false;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    if (WIFEXITED(status))
        std::fprintf(stderr, "error: %s exited with status %d\n", name, WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        std::fprintf(stderr, "error: %s was killed by signal %d\n", name, WTERMSIG(status));
    return false;
}

// Formats one row result exactly as required: ROW line, then one CHUNK line per window.
void format_row(const proto::RowResult& rr, std::string& out) {
    out.clear();
    out += "ROW " + std::to_string(rr.sequence) + " " + std::to_string(rr.chunks.size()) + "\n";
    char num[48];
    for (std::size_t j = 0; j < rr.chunks.size(); ++j) {
        out += "CHUNK " + std::to_string(j);
        for (double v : rr.chunks[j]) {
            int len = std::snprintf(num, sizeof num, " %.6f", v);
            out.append(num, static_cast<std::size_t>(len));
        }
        out += '\n';
    }
}

// Reads the ordered results from Stage 3 and writes them to the temp file.
// Success requires: every row in order, a valid Done with the right count, and
// a clean EOF afterwards (EOF alone is NOT success).
bool collect_results(int from_fd, int tmp_fd, std::string& err) {
    std::uint64_t rows = 0;
    std::string text;
    proto::Frame f;
    for (;;) {
        proto::IoResult r = proto::recv_frame(from_fd, f, err);
        if (r == proto::IoResult::CleanEof) {
            err = "result stream ended without a Done message";
            return false;
        }
        if (r != proto::IoResult::Ok) return false;  // err filled by recv_frame

        if (f.type == proto::MsgType::RowResult) {
            proto::RowResult rr;
            if (!proto::decode_row_result(f.payload, rr, err)) return false;
            if (rr.sequence != rows) {
                err = "result rows out of order: expected " + std::to_string(rows) + ", got " +
                      std::to_string(rr.sequence);
                return false;
            }
            format_row(rr, text);
            if (!proto::write_full(tmp_fd, text.data(), text.size())) {
                err = errno_text("writing the temporary output file failed");
                return false;
            }
            ++rows;
        } else if (f.type == proto::MsgType::Done) {
            std::uint64_t total = 0;
            if (!proto::decode_done(f.payload, total, err)) return false;
            if (total != rows) {
                err = "Done reports " + std::to_string(total) + " rows but " + std::to_string(rows) + " were received";
                return false;
            }
            if (proto::recv_frame(from_fd, f, err) != proto::IoResult::CleanEof) {
                err = "unexpected data after Done";
                return false;
            }
            return true;
        } else if (f.type == proto::MsgType::Error) {
            proto::ErrorMsg e;
            std::string derr;
            if (proto::decode_error(f.payload, e, derr)) err = e.text;
            else err = "malformed Error message from the pipeline";
            return false;
        } else {
            err = "unexpected message type from Stage 3";
            return false;
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    // A vanished reader must surface as EPIPE from write(), not kill us silently.
    ::signal(SIGPIPE, SIG_IGN);

    cli::Config cfg;
    std::string err;
    if (!cli::parse_args(argc, argv, cfg, err)) {
        std::fprintf(stderr, "error: %s\n%s", err.c_str(), cli::usage());
        return 2;
    }

    // ---- 1. all four pipes exist BEFORE the first fork ----
    Pipes p;
    if (!make_pipe(p.path) || !make_pipe(p.s12) || !make_pipe(p.s23) || !make_pipe(p.s3m)) {
        std::fprintf(stderr, "error: %s\n", errno_text("pipe() failed").c_str());
        close_all_except(p, -1, -1);
        return 1;
    }

    // ---- 2. fork the three sibling stages ----
    pid_t pid[3] = {-1, -1, -1};
    const char* name[3] = {"stage 1", "stage 2", "stage 3"};
    bool ok = true;
    for (int i = 0; i < 3 && ok; ++i) {
        pid[i] = spawn_stage(i + 1, p, cfg);
        if (pid[i] < 0) {
            std::fprintf(stderr, "error: %s\n", errno_text("fork() failed").c_str());
            ok = false;
        }
    }

    // ---- 3. main keeps ONLY the write end of `path` and the read end of the results ----
    close_all_except(p, p.path.w, p.s3m.r);

    // ---- 4. temporary output file (opened after the forks so no stage inherits it) ----
    char tmp_name[] = ".output.txt.XXXXXX";  // in the working directory = same filesystem as output.txt
    int tmp_fd = -1;
    if (ok) {
        tmp_fd = ::mkstemp(tmp_name);
        if (tmp_fd < 0) {
            std::fprintf(stderr, "error: %s\n", errno_text("cannot create temporary output file").c_str());
            ok = false;
        } else {
            mode_t um = ::umask(0);  // mkstemp creates 0600; give it the usual 0666 & ~umask
            ::umask(um);
            ::fchmod(tmp_fd, 0666 & ~um);
        }
    }

    // ---- 5. send the path, then read the ordered results ----
    if (ok) {
        if (!proto::send_path(p.path.w, cfg.input_path, err)) ok = false;
        close_fd(p.path.w);  // Stage 1 needs nothing more from us
        if (ok) ok = collect_results(p.s3m.r, tmp_fd, err);
        if (!ok) std::fprintf(stderr, "error: %s\n", err.c_str());
    }
    // On failure these closes make the stages see EOF / EPIPE, so they unwind and exit.
    close_fd(p.path.w);
    close_fd(p.s3m.r);

    // ---- 6. every stage that was started MUST be reaped (no zombies), success or not ----
    for (int i = 0; i < 3; ++i)
        if (!reap_ok(pid[i], name[i])) ok = false;

    // ---- 7. publish atomically, or clean up ----
    if (tmp_fd >= 0) {
        if (ok && ::fsync(tmp_fd) != 0) {
            std::fprintf(stderr, "error: %s\n", errno_text("fsync failed").c_str());
            ok = false;
        }
        if (::close(tmp_fd) != 0 && ok) {
            std::fprintf(stderr, "error: %s\n", errno_text("closing the temporary output file failed").c_str());
            ok = false;
        }
        if (ok && ::rename(tmp_name, kOutputName) != 0) {
            std::fprintf(stderr, "error: %s\n", errno_text("cannot rename temporary file to output.txt").c_str());
            ok = false;
        }
        if (!ok) ::unlink(tmp_name);  // an existing output.txt is never touched
    }
    return ok ? 0 : 1;
}
