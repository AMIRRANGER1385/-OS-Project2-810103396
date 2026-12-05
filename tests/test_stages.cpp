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

int main() {
    signal(SIGPIPE, SIG_IGN);
    std::printf("stage1\n"); test_stage1();
    std::printf("stage2\n"); test_stage2();
    std::printf("stages: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
