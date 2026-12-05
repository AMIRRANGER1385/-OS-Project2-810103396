// Stage-level tests: every stage runs in a REAL child process connected by REAL
// pipes, exactly as in the final program. A feeder process writes the stage's
// input (so inputs bigger than the pipe capacity cannot deadlock the test) and
// the parent collects everything the stage writes until EOF.
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "numeric.hpp"
#include "protocol.hpp"
#include "stages.hpp"

using namespace proto;

static int g_failed = 0, g_checks = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

static bool near(double a, double b) { return std::fabs(a - b) <= 1e-12; }

struct Run {
    std::vector<Frame> frames;  // everything the stage wrote
    IoResult end = IoResult::Error;
    int stage_exit = -1;
    int feeder_exit = -1;
};

static int wait_exit(pid_t pid) {
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

// feed(fd): writes the stage input to fd.  stage(in, out): the stage under test.
static Run run_stage(const std::function<void(int)>& feed, const std::function<int(int, int)>& stage) {
    int pin[2], pout[2];
    if (pipe(pin) != 0 || pipe(pout) != 0) { std::perror("pipe"); std::exit(2); }
    pid_t feeder = fork();
    if (feeder == 0) {
        close(pin[0]); close(pout[0]); close(pout[1]);
        feed(pin[1]);
        close(pin[1]);
        _exit(0);
    }
    pid_t st = fork();
    if (st == 0) {
        close(pin[1]); close(pout[0]);
        int rc = stage(pin[0], pout[1]);
        _exit(rc == 0 ? 0 : 1);
    }
    close(pin[0]); close(pin[1]); close(pout[1]);
    Run r;
    std::string err;
    for (;;) {
        Frame f;
        IoResult io = recv_frame(pout[0], f, err);
        if (io != IoResult::Ok) { r.end = io; break; }
        r.frames.push_back(std::move(f));
    }
    close(pout[0]);
    r.stage_exit = wait_exit(st);
    r.feeder_exit = wait_exit(feeder);
    return r;
}

static void send_arr(int fd, std::uint64_t seq, std::vector<double> v, std::vector<std::uint8_t> m) {
    ArrayMsg a; a.sequence = seq; a.values = std::move(v); a.mask = std::move(m);
    std::string e; send_array(fd, a, e);
}

static bool as_array(const Frame& f, ArrayMsg& a) {
    std::string e; return f.type == MsgType::Array && decode_array(f.payload, a, e);
}
static bool as_done(const Frame& f, std::uint64_t& n) {
    std::string e; return f.type == MsgType::Done && decode_done(f.payload, n, e);
}
static bool as_error(const Frame& f, ErrorMsg& m) {
    std::string e; return f.type == MsgType::Error && decode_error(f.payload, m, e);
}

static std::string make_tmp_dir() {
    char t[] = "/tmp/os2testXXXXXX";
    if (!mkdtemp(t)) { std::perror("mkdtemp"); std::exit(2); }
    return t;
}
static std::string write_file(const std::string& dir, const std::string& name, const std::string& content) {
    std::string p = dir + "/" + name;
    FILE* f = std::fopen(p.c_str(), "wb");
    std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
    return p;
}

static Run run_s1(const std::string& path) {
    return run_stage([&](int fd) { std::string e; send_path(fd, path, e); },
                     [](int in, int out) { return run_stage1(in, out); });
}

// =============================== Stage 1 ===================================
static void test_stage1() {
    std::string dir = make_tmp_dir();
    ArrayMsg a; std::uint64_t n; ErrorMsg e;

    // blank lines / tabs / missing final newline; sequence ignores blank lines
    Run r = run_s1(write_file(dir, "a.txt", "1 2 3\n\n  4\t5 6  \n   \n7e0"));
    CHECK(r.stage_exit == 0 && r.end == IoResult::CleanEof && r.frames.size() == 4);
    if (r.frames.size() == 4) {
        CHECK(as_array(r.frames[0], a) && a.sequence == 0 && a.values == std::vector<double>({1, 2, 3}));
        CHECK(as_array(r.frames[1], a) && a.sequence == 1 && a.values == std::vector<double>({4, 5, 6}));
        CHECK(as_array(r.frames[2], a) && a.sequence == 2 && a.values == std::vector<double>({7}));
        CHECK(a.mask == std::vector<std::uint8_t>({0}));
        CHECK(as_done(r.frames[3], n) && n == 3);
    }

    // outliers are only MARKED: 0..99 keeps order and length, 0 and 99 flagged
    std::string row;
    for (int i = 0; i < 100; ++i) row += std::to_string(i) + " ";
    r = run_s1(write_file(dir, "b.txt", row + "\n"));
    CHECK(r.stage_exit == 0 && r.frames.size() == 2 && as_array(r.frames[0], a));
    CHECK(a.values.size() == 100 && a.values[0] == 0 && a.values[99] == 99 && a.values[50] == 50);
    CHECK(a.mask.size() == 100 && a.mask[0] == 1 && a.mask[99] == 1 && a.mask[1] == 0 && a.mask[98] == 0);

    // empty / whitespace-only file => zero rows, still a valid Done
    for (const char* content : {"", "\n\n", "  \t \n"}) {
        r = run_s1(write_file(dir, "e.txt", content));
        CHECK(r.stage_exit == 0 && r.frames.size() == 1 && as_done(r.frames[0], n) && n == 0);
    }

    // invalid token: error mentions the PHYSICAL line number (blank lines count)
    r = run_s1(write_file(dir, "bad.txt", "1 2\n\n\n3 abc\n5\n"));
    CHECK(r.stage_exit != 0 && r.frames.size() == 2 && as_array(r.frames[0], a));
    CHECK(r.frames.size() == 2 && as_error(r.frames[1], e) && e.code == kErrInput);
    CHECK(e.text.find("line 4") != std::string::npos);
    CHECK(r.end == IoResult::CleanEof);  // stage closed its pipe even on failure

    for (const char* bad : {"1 NaN\n", "inf\n", "1e101\n", "1e-400\n", "1,5\n", "0x10\n", "1 2\r\n"}) {
        r = run_s1(write_file(dir, "bad2.txt", bad));
        CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e) && e.code == kErrInput);
    }

    // more than 100000 numbers in one row
    std::string big;
    for (int i = 0; i < 100001; ++i) big += "1 ";
    r = run_s1(write_file(dir, "big.txt", big + "\n"));
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e) && e.code == kErrInput);
    // exactly 100000 is fine
    r = run_s1(write_file(dir, "ok100k.txt", big.substr(0, big.size() - 2) + "\n"));
    CHECK(r.stage_exit == 0 && r.frames.size() == 2 && as_array(r.frames[0], a) && a.values.size() == 100000);

    // missing file / directory / garbage Path message
    r = run_s1(dir + "/does-not-exist.txt");
    CHECK(r.stage_exit != 0 && r.frames.size() == 1 && as_error(r.frames[0], e) && e.code == kErrIo);
    r = run_s1(dir);  // opening a directory succeeds, reading it does not
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e) && e.code == kErrIo);
    r = run_stage([](int fd) { std::string x; send_done(fd, 1, x); }, [](int i, int o) { return run_stage1(i, o); });
    CHECK(r.stage_exit != 0 && r.frames.size() == 1 && as_error(r.frames[0], e));
    r = run_stage([](int) {}, [](int i, int o) { return run_stage1(i, o); });  // EOF, no path at all
    CHECK(r.stage_exit != 0 && r.frames.size() == 1 && as_error(r.frames[0], e));
}

// =============================== Stage 2 ===================================
static Run run_s2(const std::function<void(int)>& feed) {
    return run_stage(feed, [](int in, int out) { return run_stage2(in, out); });
}

static void test_stage2() {
    ArrayMsg a; std::uint64_t n; ErrorMsg e;
    std::string x;

    Run r = run_s2([](int fd) {
        std::string e2;
        send_arr(fd, 0, {1, 2, 3, 4, 5}, {0, 0, 0, 0, 0});
        send_arr(fd, 1, {7, 7, 7}, {0, 0, 0});                 // constant row => zeros
        send_arr(fd, 2, {-5, 100, 5}, {0, 1, 0});               // outlier takes part in Min/Max
        send_arr(fd, 3, {-2e100 / 2, 1e100}, {0, 0});           // extreme magnitudes
        send_done(fd, 4, e2);
    });
    CHECK(r.stage_exit == 0 && r.end == IoResult::CleanEof && r.frames.size() == 5);
    if (r.frames.size() == 5) {
        CHECK(as_array(r.frames[0], a) && a.sequence == 0 && near(a.values[0], 0) && near(a.values[2], 0.5) && near(a.values[4], 1));
        CHECK(as_array(r.frames[1], a) && a.values == std::vector<double>(3, 0.0));
        CHECK(as_array(r.frames[2], a) && a.sequence == 2);
        CHECK(near(a.values[0], 0.0) && near(a.values[1], 1.0) && near(a.values[2], 10.0 / 105.0));
        CHECK(a.mask == std::vector<std::uint8_t>({0, 1, 0}));  // mask forwarded unchanged
        CHECK(as_array(r.frames[3], a) && near(a.values[0], 0.0) && near(a.values[1], 1.0));
        CHECK(as_done(r.frames[4], n) && n == 4);
    }

    // zero rows is fine
    r = run_s2([](int fd) { std::string e2; send_done(fd, 0, e2); });
    CHECK(r.stage_exit == 0 && r.frames.size() == 1 && as_done(r.frames[0], n) && n == 0);

    // upstream Error is forwarded verbatim and makes the stage fail
    r = run_s2([](int fd) {
        std::string e2;
        send_arr(fd, 0, {1, 2}, {0, 0});
        send_error(fd, kErrInput, "line 9: boom", e2);
    });
    CHECK(r.stage_exit != 0 && r.frames.size() == 2 && as_error(r.frames[1], e));
    CHECK(e.code == kErrInput && e.text == "line 9: boom");

    // EOF without Done
    r = run_s2([](int fd) { send_arr(fd, 0, {1, 2}, {0, 0}); });
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e) && e.code == kErrProtocol);
    // truncated frame
    r = run_s2([](int fd) {
        std::vector<std::uint8_t> p; std::string e2;
        ArrayMsg m; m.values = {1, 2}; m.mask = {0, 0};
        encode_array(m, p, e2);
        auto bytes = build_frame(MsgType::Array, p);
        write_full(fd, bytes.data(), bytes.size() - 5);
    });
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    // rows out of order, wrong Done count, data after Done, unexpected type
    r = run_s2([](int fd) { send_arr(fd, 1, {1, 2}, {0, 0}); });
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    r = run_s2([](int fd) { std::string e2; send_arr(fd, 0, {1, 2}, {0, 0}); send_done(fd, 5, e2); });
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    r = run_s2([](int fd) { std::string e2; send_done(fd, 0, e2); send_done(fd, 0, e2); });
    CHECK(r.stage_exit != 0);
    r = run_s2([](int fd) { std::string e2; send_path(fd, "x", e2); });
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
}

// =============================== Stage 3 ===================================
static Run run_s3(const std::function<void(int)>& feed, std::size_t w, unsigned c) {
    return run_stage(feed, [=](int in, int out) { return run_stage3(in, out, w, c); });
}

// deterministic "normalised" test data in [0,1] plus an outlier mask
static void make_row(std::size_t n, unsigned seed, std::vector<double>& v, std::vector<std::uint8_t>& m) {
    v.resize(n);
    m.resize(n);
    unsigned s = seed * 2654435761u + 12345u;
    for (std::size_t i = 0; i < n; ++i) {
        s = s * 1664525u + 1013904223u;
        v[i] = static_cast<double>((s >> 8) & 0xFFFF) / 65535.0;
        m[i] = ((s >> 4) % 5 == 0) ? 1 : 0;  // ~20% outliers, often consecutive
    }
}

// what the answer must be, computed window by window with the pure function
static std::vector<std::vector<double>> expected_chunks(const std::vector<double>& v,
                                                        const std::vector<std::uint8_t>& m, std::size_t w) {
    std::vector<std::vector<double>> out;
    for (std::size_t j = 0; j < v.size() / w; ++j) out.push_back(num::repair_window(&v[j * w], &m[j * w], w));
    return out;
}

static void check_row_result(const Frame& f, std::uint64_t seq, const std::vector<std::vector<double>>& want) {
    RowResult rr; std::string e;
    CHECK(f.type == MsgType::RowResult && decode_row_result(f.payload, rr, e));
    CHECK(rr.sequence == seq && rr.chunks.size() == want.size());
    bool same = rr.chunks.size() == want.size();
    for (std::size_t j = 0; same && j < want.size(); ++j) same = (rr.chunks[j] == want[j]);
    CHECK(same);
}

static void test_stage3() {
    std::uint64_t n; ErrorMsg e;

    // several rows: partial tail dropped, n < W, n == W, multiple of W; C = 1..4
    for (unsigned c = 1; c <= 4; ++c) {
        const std::size_t w = 4;
        const std::size_t lens[] = {3, 4, 5, 8, 19, 23, 40};  // 19 = 4 windows + 3 dropped
        Run r = run_s3(
            [&](int fd) {
                std::string e2;
                for (std::size_t i = 0; i < 7; ++i) {
                    std::vector<double> v; std::vector<std::uint8_t> m;
                    make_row(lens[i], static_cast<unsigned>(i), v, m);
                    send_arr(fd, i, v, m);
                }
                send_done(fd, 7, e2);
            },
            w, c);
        CHECK(r.stage_exit == 0 && r.end == IoResult::CleanEof && r.frames.size() == 8);
        if (r.frames.size() == 8) {
            for (std::size_t i = 0; i < 7; ++i) {
                std::vector<double> v; std::vector<std::uint8_t> m;
                make_row(lens[i], static_cast<unsigned>(i), v, m);
                check_row_result(r.frames[i], i, expected_chunks(v, m, w));
            }
            CHECK(as_done(r.frames[7], n) && n == 7);
        }
    }

    // K = 0: no worker, but the row still gets a result with zero chunks
    Run r = run_s3([](int fd) { std::string e2; send_arr(fd, 0, {0.1, 0.2, 0.3}, {0, 1, 0}); send_done(fd, 1, e2); }, 4, 4);
    CHECK(r.stage_exit == 0 && r.frames.size() == 2);
    if (r.frames.size() == 2) check_row_result(r.frames[0], 0, {});

    // spec example through the whole stage: window [0.10 0.90 0.80 0.40], mask 0110
    r = run_s3([](int fd) { std::string e2; send_arr(fd, 0, {0.10, 0.90, 0.80, 0.40}, {0, 1, 1, 0}); send_done(fd, 1, e2); }, 4, 2);
    {
        RowResult rr; std::string e2;
        CHECK(r.frames.size() == 2 && decode_row_result(r.frames[0].payload, rr, e2) && rr.chunks.size() == 1);
        if (rr.chunks.size() == 1)
            CHECK(near(rr.chunks[0][0], 0.10) && near(rr.chunks[0][1], 0.25) && near(rr.chunks[0][2], 0.25) && near(rr.chunks[0][3], 0.40));
    }

    // window isolation: a healthy value in the NEXT window must not repair this one
    r = run_s3([](int fd) { std::string e2; send_arr(fd, 0, {9, 9, 0.7, 0.7}, {1, 1, 0, 0}); send_done(fd, 1, e2); }, 2, 4);
    {
        RowResult rr; std::string e2;
        CHECK(r.frames.size() == 2 && decode_row_result(r.frames[0].payload, rr, e2) && rr.chunks.size() == 2);
        if (rr.chunks.size() == 2) CHECK(rr.chunks[0] == std::vector<double>({0.0, 0.0}) && rr.chunks[1] == std::vector<double>({0.7, 0.7}));
    }

    // many windows (1000) with W = 2, C = 4 and C = 1
    for (unsigned c : {4u, 1u}) {
        std::vector<double> v; std::vector<std::uint8_t> m;
        make_row(2001, 77, v, m);
        r = run_s3([&](int fd) { std::string e2; send_arr(fd, 0, v, m); send_done(fd, 1, e2); }, 2, c);
        CHECK(r.stage_exit == 0 && r.frames.size() == 2);
        if (r.frames.size() == 2) check_row_result(r.frames[0], 0, expected_chunks(v, m, 2));
    }

    // LARGE replies (> pipe capacity): default W, 100000 samples => 2 workers, 353 KB each
    {
        std::vector<double> v; std::vector<std::uint8_t> m;
        make_row(100000, 5, v, m);
        std::vector<double> v2; std::vector<std::uint8_t> m2;
        make_row(88200, 6, v2, m2);
        r = run_s3(
            [&](int fd) {
                std::string e2;
                send_arr(fd, 0, v, m);
                send_arr(fd, 1, v2, m2);
                send_done(fd, 2, e2);
            },
            44100, 4);
        CHECK(r.stage_exit == 0 && r.frames.size() == 3);
        if (r.frames.size() == 3) {
            check_row_result(r.frames[0], 0, expected_chunks(v, m, 44100));
            check_row_result(r.frames[1], 1, expected_chunks(v2, m2, 44100));
            CHECK(as_done(r.frames[2], n) && n == 2);
        }
    }

    // zero rows
    r = run_s3([](int fd) { std::string e2; send_done(fd, 0, e2); }, 4, 4);
    CHECK(r.stage_exit == 0 && r.frames.size() == 1 && as_done(r.frames[0], n) && n == 0);

    // upstream Error forwarded; EOF without Done; wrong order; wrong count; extra data
    r = run_s3([](int fd) { std::string e2; send_arr(fd, 0, {0.1, 0.2}, {0, 0}); send_error(fd, kErrInput, "line 3: bad", e2); }, 2, 2);
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e) && e.code == kErrInput && e.text == "line 3: bad");
    r = run_s3([](int fd) { send_arr(fd, 0, {0.1, 0.2}, {0, 0}); }, 2, 2);
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    r = run_s3([](int fd) { send_arr(fd, 3, {0.1, 0.2}, {0, 0}); }, 2, 2);
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    r = run_s3([](int fd) { std::string e2; send_done(fd, 9, e2); }, 2, 2);
    CHECK(r.stage_exit != 0 && !r.frames.empty() && as_error(r.frames.back(), e));
    r = run_s3([](int fd) { std::string e2; send_done(fd, 0, e2); send_done(fd, 0, e2); }, 2, 2);
    CHECK(r.stage_exit != 0);
}

// ----------------- downstream reader vanished (EPIPE, SIGPIPE ignored) -----------------
// Every stage must fail with a NORMAL non-zero exit (not die from a signal, not hang).
static void test_reader_gone() {
    std::string dir = make_tmp_dir();
    std::string file = write_file(dir, "r.txt", "1 2 3 4 5 6 7 8\n1 2 3 4 5 6 7 8\n");
    for (int which = 1; which <= 3; ++which) {
        int pin[2], pout[2];
        if (pipe(pin) != 0 || pipe(pout) != 0) std::exit(2);
        std::string e;
        if (which == 1) send_path(pin[1], file, e);
        else {
            send_arr(pin[1], 0, {0.1, 0.5, 0.2, 0.9, 0.3, 0.4, 0.8, 0.7}, {0, 0, 0, 0, 0, 0, 0, 0});
            send_done(pin[1], 1, e);
        }
        close(pin[1]);
        close(pout[0]);  // nobody reads the output any more
        pid_t pid = fork();
        if (pid == 0) {
            int rc = which == 1 ? run_stage1(pin[0], pout[1]) : which == 2 ? run_stage2(pin[0], pout[1]) : run_stage3(pin[0], pout[1], 4, 2);
            _exit(rc == 0 ? 0 : 1);
        }
        close(pin[0]); close(pout[1]);
        int st = 0;
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1);
    }
}

int main() {
    signal(SIGPIPE, SIG_IGN);
    std::printf("stage1\n"); test_stage1();
    std::printf("stage2\n"); test_stage2();
    std::printf("stage3\n"); test_stage3();
    std::printf("reader_gone\n"); test_reader_gone();
    std::printf("stages: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
