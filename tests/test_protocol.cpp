// Unit tests for the IPC protocol (src/protocol.cpp).
// Build/run with:  make test   (the binary is wrapped in `timeout` by the Makefile)
#include "protocol.hpp"

#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace proto;

static int g_failed = 0;
static int g_checks = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        ++g_checks;                                                         \
        if (!(cond)) {                                                      \
            ++g_failed;                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)

struct Pipe {
    int r = -1, w = -1;
    Pipe() {
        int fds[2];
        if (pipe(fds) != 0) { std::perror("pipe"); std::exit(2); }
        r = fds[0];
        w = fds[1];
    }
};

static std::vector<double> make_values(std::size_t n, double seed) {
    std::vector<double> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = seed + static_cast<double>(i) * 0.000123 - 7.0;
    return v;
}

static void reap(pid_t pid) {
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

// ---------------------------------------------------------------- roundtrips
static void test_roundtrip_small() {
    Pipe p;
    std::string err;
    CHECK(send_path(p.w, "data/input.txt", err));
    ArrayMsg a;
    a.sequence = 7;
    a.values = {1.5, -2.25, 0.0, 1e100};
    a.mask = {0, 1, 0, 1};
    CHECK(send_array(p.w, a, err));
    WorkerReply wr;
    wr.window_id = 3;
    wr.values = {0.1, 0.2};
    CHECK(send_worker_reply(p.w, wr, err));
    RowResult rr;
    rr.sequence = 9;
    rr.chunks = {{0.5, 0.25}, {1.0, 0.0}, {0.125, 0.75}};
    CHECK(send_row_result(p.w, rr, err));
    CHECK(send_done(p.w, 42, err));
    CHECK(send_error(p.w, kErrWorker, "boom", err));
    close(p.w);

    Frame f;
    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::Path);
    std::string path;
    CHECK(decode_path(f.payload, path, err) && path == "data/input.txt");

    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::Array);
    ArrayMsg a2;
    CHECK(decode_array(f.payload, a2, err));
    CHECK(a2.sequence == 7 && a2.values == a.values && a2.mask == a.mask);

    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::WorkerReply);
    WorkerReply wr2;
    CHECK(decode_worker_reply(f.payload, wr2, err) && wr2.window_id == 3 && wr2.values == wr.values);

    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::RowResult);
    RowResult rr2;
    CHECK(decode_row_result(f.payload, rr2, err) && rr2.sequence == 9 && rr2.chunks == rr.chunks);

    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::Done);
    std::uint64_t rows = 0;
    CHECK(decode_done(f.payload, rows, err) && rows == 42);

    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::Error);
    ErrorMsg e;
    CHECK(decode_error(f.payload, e, err) && e.code == kErrWorker && e.text == "boom");

    CHECK(recv_frame(p.r, f, err) == IoResult::CleanEof);  // stream ends between frames
    close(p.r);
}

// ----------------------------------- big messages (> pipe capacity, 64 KiB)
static void test_large_transfer() {
    Pipe p;
    pid_t pid = fork();
    if (pid == 0) {
        close(p.r);
        std::string err;
        ArrayMsg a;
        a.sequence = 123456789012ull;
        a.values = make_values(kMaxSamples, 1.0);
        a.mask.assign(kMaxSamples, 0);
        for (std::size_t i = 0; i < kMaxSamples; i += 997) a.mask[i] = 1;
        bool ok = send_array(p.w, a, err);
        RowResult rr;
        rr.sequence = 5;
        rr.chunks = {make_values(44100, 2.0), make_values(44100, 3.0)};
        ok = ok && send_row_result(p.w, rr, err);
        _exit(ok ? 0 : 1);
    }
    close(p.w);
    std::string err;
    Frame f;
    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::Array);
    ArrayMsg a;
    CHECK(decode_array(f.payload, a, err));
    CHECK(a.sequence == 123456789012ull && a.values == make_values(kMaxSamples, 1.0));
    bool mask_ok = a.mask.size() == kMaxSamples;
    for (std::size_t i = 0; mask_ok && i < kMaxSamples; ++i)
        mask_ok = a.mask[i] == ((i % 997 == 0) ? 1 : 0);
    CHECK(mask_ok);
    CHECK(recv_frame(p.r, f, err) == IoResult::Ok && f.type == MsgType::RowResult);
    RowResult rr;
    CHECK(decode_row_result(f.payload, rr, err) && rr.chunks.size() == 2);
    CHECK(rr.chunks[0] == make_values(44100, 2.0) && rr.chunks[1] == make_values(44100, 3.0));
    CHECK(recv_frame(p.r, f, err) == IoResult::CleanEof);
    close(p.r);
    reap(pid);
}

// ------------- partial reads (1 byte at a time) + EINTR (signals w/o SA_RESTART)
static volatile sig_atomic_t g_signals = 0;
static void on_alarm(int) { g_signals = g_signals + 1; }

static void test_drip_and_eintr() {
    Pipe p;
    ArrayMsg a;
    a.sequence = 77;
    a.values = make_values(50, 0.5);
    a.mask.assign(50, 0);
    a.mask[3] = 1;
    std::vector<std::uint8_t> payload;
    std::string err;
    CHECK(encode_array(a, payload, err));
    std::vector<std::uint8_t> bytes = build_frame(MsgType::Array, payload);

    pid_t pid = fork();
    if (pid == 0) {
        close(p.r);
        for (std::uint8_t b : bytes) {  // one byte per write() => reader sees partial reads
            if (write(p.w, &b, 1) != 1) _exit(1);
            usleep(200);
        }
        _exit(0);
    }
    close(p.w);

    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // deliberately NO SA_RESTART => read() fails with EINTR
    sigaction(SIGALRM, &sa, nullptr);
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 300;
    it.it_value = it.it_interval;
    setitimer(ITIMER_REAL, &it, nullptr);

    Frame f;
    IoResult r = recv_frame(p.r, f, err);

    struct itimerval off;
    std::memset(&off, 0, sizeof off);
    setitimer(ITIMER_REAL, &off, nullptr);
    signal(SIGALRM, SIG_DFL);

    CHECK(r == IoResult::Ok);
    ArrayMsg b;
    CHECK(decode_array(f.payload, b, err) && b.values == a.values && b.mask == a.mask);
    CHECK(g_signals > 0);  // proves EINTR really happened and was survived
    std::printf("  (survived %d interrupting signals)\n", static_cast<int>(g_signals));
    close(p.r);
    reap(pid);
}

// ----------------------------------------------------- stream-level failures
static IoResult recv_raw(const std::vector<std::uint8_t>& raw, std::string& err) {
    Pipe p;
    if (!raw.empty()) CHECK(write_full(p.w, raw.data(), raw.size()));
    close(p.w);
    Frame f;
    IoResult r = recv_frame(p.r, f, err);
    close(p.r);
    return r;
}

static void test_stream_failures() {
    std::string err;
    CHECK(recv_raw({}, err) == IoResult::CleanEof);

    std::vector<std::uint8_t> done;
    encode_done(5, done);
    std::vector<std::uint8_t> frame = build_frame(MsgType::Done, done);

    std::vector<std::uint8_t> half_header(frame.begin(), frame.begin() + 5);
    CHECK(recv_raw(half_header, err) == IoResult::Truncated);

    std::vector<std::uint8_t> half_payload(frame.begin(), frame.end() - 3);
    CHECK(recv_raw(half_payload, err) == IoResult::Truncated);

    std::vector<std::uint8_t> header_only(frame.begin(), frame.begin() + kHeaderSize);
    CHECK(recv_raw(header_only, err) == IoResult::Truncated);  // payload promised, never came

    std::vector<std::uint8_t> bad_magic = frame;
    bad_magic[0] ^= 0xFF;
    CHECK(recv_raw(bad_magic, err) == IoResult::Error);

    std::vector<std::uint8_t> bad_type = frame;
    bad_type[4] = 99;
    CHECK(recv_raw(bad_type, err) == IoResult::Error);

    std::vector<std::uint8_t> huge_len = frame;  // length field = 0xFFFFFFFF
    huge_len[8] = huge_len[9] = huge_len[10] = huge_len[11] = 0xFF;
    CHECK(recv_raw(huge_len, err) == IoResult::Error);

    std::vector<std::uint8_t> just_over = frame;  // kMaxPayload + 1
    std::uint32_t over = static_cast<std::uint32_t>(kMaxPayload + 1);
    for (int i = 0; i < 4; ++i) just_over[8 + i] = static_cast<std::uint8_t>((over >> (8 * i)) & 0xFF);
    CHECK(recv_raw(just_over, err) == IoResult::Error);
}

// ------------------------------------------------------------ strict decoders
static void test_decoder_rejections() {
    std::string err;
    std::vector<std::uint8_t> p;

    ArrayMsg a;
    a.values = {1, 2, 3};
    a.mask = {0, 0, 0};
    CHECK(encode_array(a, p, err));
    ArrayMsg out;
    CHECK(decode_array(p, out, err));

    std::vector<std::uint8_t> bad = p;
    bad.back() = 2;  // mask value 2
    CHECK(!decode_array(bad, out, err));

    bad = p;
    bad.push_back(0);  // trailing byte
    CHECK(!decode_array(bad, out, err));

    bad = p;
    bad.pop_back();  // missing byte
    CHECK(!decode_array(bad, out, err));

    bad = p;
    for (int i = 0; i < 8; ++i) bad[12 + i] = (i < 6) ? 0 : (i == 6 ? 0xF8 : 0x7F);  // first value = NaN pattern
    bad[18] = 0xF8;
    bad[19] = 0x7F;
    CHECK(!decode_array(bad, out, err));

    bad = p;
    bad[8] = 0; bad[9] = 0; bad[10] = 0; bad[11] = 0;  // n = 0
    CHECK(!decode_array(bad, out, err));

    // encoders reject invalid input too
    ArrayMsg e;
    CHECK(!encode_array(e, p, err));  // empty
    e.values = {1.0};
    e.mask = {0, 0};
    CHECK(!encode_array(e, p, err));  // length mismatch
    e.mask = {3};
    CHECK(!encode_array(e, p, err));  // bad mask value
    e.values.assign(kMaxSamples + 1, 0.0);
    e.mask.assign(kMaxSamples + 1, 0);
    CHECK(!encode_array(e, p, err));  // > 100000

    // path
    std::string path;
    CHECK(!encode_path("", p, err));
    CHECK(!encode_path(std::string("a\0b", 3), p, err));
    CHECK(!encode_path(std::string(kMaxPathLen + 1, 'x'), p, err));
    CHECK(encode_path(std::string(kMaxPathLen, 'x'), p, err) && decode_path(p, path, err));
    CHECK(encode_path("abc", p, err));
    p.push_back('!');
    CHECK(!decode_path(p, path, err));  // length mismatch

    // row result: chunks must be in window order
    RowResult rr;
    rr.chunks = {{1.0}, {2.0}};
    CHECK(encode_row_result(rr, p, err));
    RowResult rr2;
    CHECK(decode_row_result(p, rr2, err));
    std::vector<std::uint8_t> swapped = p;
    swapped[12] = 1;  // first chunk's window id := 1
    CHECK(!decode_row_result(swapped, rr2, err));
    std::vector<std::uint8_t> lying = p;
    lying[8] = 0xFF;  // chunk_count enormous
    CHECK(!decode_row_result(lying, rr2, err));
    RowResult empty_row;  // row with zero complete windows is legal
    CHECK(encode_row_result(empty_row, p, err) && decode_row_result(p, rr2, err) && rr2.chunks.empty());

    // done / error
    std::uint64_t rows;
    std::vector<std::uint8_t> d;
    encode_done(1, d);
    d.push_back(0);
    CHECK(!decode_done(d, rows, err));
    ErrorMsg em;
    em.code = 1;
    em.text = std::string(2000, 'z');
    encode_error(em, p);  // text is truncated on encode
    ErrorMsg em2;
    CHECK(decode_error(p, em2, err) && em2.text.size() == kMaxErrorText);
}

// --------------------------------------------------------------------- EPIPE
static void test_epipe() {
    signal(SIGPIPE, SIG_IGN);  // exactly what main must do
    Pipe p;
    close(p.r);  // reader disappears
    errno = 0;
    char c = 'x';
    CHECK(!write_full(p.w, &c, 1));
    CHECK(errno == EPIPE);
    std::string err;
    CHECK(!send_done(p.w, 1, err));
    CHECK(!err.empty());
    close(p.w);
}

int main() {
    signal(SIGPIPE, SIG_IGN);
    std::printf("roundtrip_small\n");       test_roundtrip_small();
    std::printf("large_transfer\n");        test_large_transfer();
    std::printf("drip_and_eintr\n");        test_drip_and_eintr();
    std::printf("stream_failures\n");       test_stream_failures();
    std::printf("decoder_rejections\n");    test_decoder_rejections();
    std::printf("epipe\n");                 test_epipe();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
