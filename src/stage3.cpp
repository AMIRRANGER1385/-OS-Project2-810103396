// Stage 3: windowing + one worker process per complete window.
//
//  * K = n / W complete windows; the incomplete tail is dropped.
//  * For every window ONE worker is created with fork(). The worker repairs the
//    outliers of its window and sends the corrected values to Stage 3 through a
//    PRIVATE pipe (it never touches the pipe to main), then _exit()s.
//  * Scheduling = "Processing Batch": at most C workers are created, then the
//    answer of every worker is READ (in window order) and only after that are
//    all of them reaped with waitpid(). The number of created-but-not-yet-
//    reaped workers therefore never exceeds C, and the workers of a batch run
//    in parallel.
//  * Deadlock avoidance: a reply (up to ~350 KB for W = 44100) is larger than
//    the pipe capacity (64 KiB), so a worker blocks in write() until Stage 3
//    reads. Stage 3 therefore ALWAYS drains the pipes BEFORE calling waitpid().
//    No sleep() / guessing is used.
//  * File descriptors: right after fork() the parent closes the write end of the
//    private pipe (a stray write end would delay EOF and leak into later
//    workers); each child closes everything except the write end of its own pipe.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "numeric.hpp"
#include "protocol.hpp"
#include "stages.hpp"

namespace {

std::string errno_text(const std::string& what) { return what + ": " + std::strerror(errno); }

int fail_down(int out_fd, std::uint32_t code, const std::string& msg) {
    std::fprintf(stderr, "stage3: %s\n", msg.c_str());
    std::string ignored;
    proto::send_error(out_fd, code, msg, ignored);
    return 1;
}

struct Worker {
    pid_t pid = -1;
    int rfd = -1;                 // read end of this worker's private pipe
    std::uint32_t window = 0;
};

bool reap(pid_t pid, int& status) {
    for (;;) {
        pid_t r = ::waitpid(pid, &status, 0);
        if (r == pid) return true;
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
}

// Reads and discards until EOF, then closes. Used so a failing batch can still
// be finished without leaving a worker blocked in write().
void drain_and_close(int fd) {
    char buf[1 << 16];
    for (;;) {
        ssize_t r = ::read(fd, buf, sizeof buf);
        if (r > 0) continue;
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
}

// Code of a worker process. Never returns, never runs destructors / atexit.
[[noreturn]] void worker_main(int wfd, const double* values, const std::uint8_t* mask, std::size_t w,
                              std::uint32_t window_id) {
    proto::WorkerReply rep;
    rep.window_id = window_id;
    rep.values = num::repair_window(values, mask, w);
    std::string err;
    bool ok = proto::send_worker_reply(wfd, rep, err);
    ::close(wfd);
    ::_exit(ok ? 0 : 1);
}

// Reads ONE valid reply from a worker pipe and checks it.
bool read_reply(const Worker& wk, std::size_t w, std::vector<double>& out, std::string& err) {
    proto::Frame f;
    std::string e;
    proto::IoResult r = proto::recv_frame(wk.rfd, f, e);
    if (r != proto::IoResult::Ok) {
        err = "worker for window " + std::to_string(wk.window) + ": no valid reply (" + e + ")";
        return false;
    }
    proto::WorkerReply rep;
    if (f.type != proto::MsgType::WorkerReply || !proto::decode_worker_reply(f.payload, rep, e)) {
        err = "worker for window " + std::to_string(wk.window) + ": malformed reply " + e;
        return false;
    }
    if (rep.window_id != wk.window || rep.values.size() != w) {
        err = "worker for window " + std::to_string(wk.window) + ": reply has wrong window id or size";
        return false;
    }
    proto::Frame extra;
    if (proto::recv_frame(wk.rfd, extra, e) != proto::IoResult::CleanEof) {  // exactly one message
        err = "worker for window " + std::to_string(wk.window) + ": unexpected extra data";
        return false;
    }
    out = std::move(rep.values);
    return true;
}

// Processes one row. On failure everything that was started has been drained
// and reaped before returning.
bool process_row(const proto::ArrayMsg& row, std::size_t w, unsigned c, int in_fd, int out_fd,
                 proto::RowResult& result, std::string& err) {
    const std::size_t k = num::window_count(row.values.size(), w);  // complete windows only
    result.sequence = row.sequence;
    result.chunks.assign(k, std::vector<double>());
    std::string first_error;

    for (std::size_t base = 0; base < k; base += c) {
        const std::size_t count = std::min<std::size_t>(c, k - base);
        std::vector<Worker> batch;
        batch.reserve(count);

        // ---- 1. create up to C workers (they run in parallel) ----
        for (std::size_t i = 0; i < count; ++i) {
            int fds[2];
            if (::pipe(fds) != 0) { first_error = errno_text("pipe"); break; }
            pid_t pid = ::fork();
            if (pid < 0) {
                first_error = errno_text("fork");
                ::close(fds[0]);
                ::close(fds[1]);
                break;
            }
            if (pid == 0) {  // ---- worker ----
                ::close(fds[0]);
                ::close(in_fd);
                ::close(out_fd);
                for (const Worker& other : batch) ::close(other.rfd);  // read ends of earlier siblings
                const std::size_t j = base + i;
                worker_main(fds[1], row.values.data() + j * w, row.mask.data() + j * w, w,
                            static_cast<std::uint32_t>(j));
            }
            ::close(fds[1]);  // parent: only the read end is needed
            Worker wk;
            wk.pid = pid;
            wk.rfd = fds[0];
            wk.window = static_cast<std::uint32_t>(base + i);
            batch.push_back(wk);
        }

        // ---- 2. read every reply BEFORE waitpid (large replies exceed the pipe capacity) ----
        for (const Worker& wk : batch) {
            std::string e;
            if (first_error.empty() && !read_reply(wk, w, result.chunks[wk.window], e)) first_error = e;
            drain_and_close(wk.rfd);  // on failure: lets the worker finish; on success: immediate EOF
        }

        // ---- 3. reap the whole batch ----
        for (const Worker& wk : batch) {
            int status = 0;
            if (!reap(wk.pid, status)) {
                if (first_error.empty()) first_error = errno_text("waitpid");
            } else if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
                if (first_error.empty())
                    first_error = "worker for window " + std::to_string(wk.window) + " exited abnormally";
            }
        }
        if (!first_error.empty()) {
            err = first_error;
            return false;
        }
    }
    return true;
}

int stage3_body(int in_fd, int out_fd, std::size_t w, unsigned c) {
    if (w < 1 || c < 1) return fail_down(out_fd, proto::kErrInternal, "invalid window size or worker limit");
    std::string err;
    proto::Frame f;
    std::uint64_t expected = 0;
    for (;;) {
        proto::IoResult r = proto::recv_frame(in_fd, f, err);
        if (r == proto::IoResult::CleanEof)
            return fail_down(out_fd, proto::kErrProtocol, "stage 2 closed the pipe without a Done message");
        if (r != proto::IoResult::Ok) return fail_down(out_fd, proto::kErrProtocol, "receive failed: " + err);

        switch (f.type) {
            case proto::MsgType::Array: {
                proto::ArrayMsg row;
                if (!proto::decode_array(f.payload, row, err))
                    return fail_down(out_fd, proto::kErrProtocol, "bad Array message: " + err);
                if (row.sequence != expected)
                    return fail_down(out_fd, proto::kErrProtocol,
                                     "rows out of order: expected " + std::to_string(expected) + ", got " +
                                         std::to_string(row.sequence));
                proto::RowResult result;
                if (!process_row(row, w, c, in_fd, out_fd, result, err))
                    return fail_down(out_fd, proto::kErrWorker, "row " + std::to_string(row.sequence) + ": " + err);
                if (!proto::send_row_result(out_fd, result, err)) {  // K == 0 still sends a (chunk-less) result
                    std::fprintf(stderr, "stage3: %s\n", err.c_str());
                    return 1;
                }
                ++expected;
                break;
            }
            case proto::MsgType::Done: {
                std::uint64_t total = 0;
                if (!proto::decode_done(f.payload, total, err))
                    return fail_down(out_fd, proto::kErrProtocol, "bad Done message: " + err);
                if (total != expected)
                    return fail_down(out_fd, proto::kErrProtocol,
                                     "Done says " + std::to_string(total) + " rows but " +
                                         std::to_string(expected) + " arrived");
                if (proto::recv_frame(in_fd, f, err) != proto::IoResult::CleanEof)
                    return fail_down(out_fd, proto::kErrProtocol, "unexpected data after Done");
                if (!proto::send_done(out_fd, total, err)) {
                    std::fprintf(stderr, "stage3: %s\n", err.c_str());
                    return 1;
                }
                return 0;
            }
            case proto::MsgType::Error: {
                proto::ErrorMsg e;
                if (!proto::decode_error(f.payload, e, err)) {
                    e.code = proto::kErrProtocol;
                    e.text = "malformed Error message: " + err;
                }
                std::string ignored;
                proto::send_error(out_fd, e.code, e.text, ignored);
                return 1;
            }
            default:
                return fail_down(out_fd, proto::kErrProtocol, "unexpected message type from stage 2");
        }
    }
}

}  // namespace

int run_stage3(int from_stage2_fd, int to_main_fd, std::size_t window_size, unsigned worker_limit) {
    int rc = stage3_body(from_stage2_fd, to_main_fd, window_size, worker_limit);
    ::close(from_stage2_fd);
    ::close(to_main_fd);
    return rc;
}
