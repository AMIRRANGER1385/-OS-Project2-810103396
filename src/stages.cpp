// Stage 1 (outlier detection) and Stage 2 (normalisation).
// Stage 3 (windowing + workers) lives in stage3.cpp.
//
// Stream contract between neighbouring stages (see protocol.hpp):
//     Array* , Done      -- success (Done carries the number of rows sent)
//     Array* , Error     -- failure: the failing stage sends Error downstream,
//                           every later stage forwards it and exits non-zero
// A stage that sees EOF before Done reports a protocol error.
#include "stages.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "numeric.hpp"
#include "protocol.hpp"

namespace {

std::string errno_text(const std::string& what) { return what + ": " + std::strerror(errno); }

// Reports a failure: stderr + best-effort Error message downstream.
int fail_down(const char* who, int out_fd, std::uint32_t code, const std::string& msg) {
    std::fprintf(stderr, "%s: %s\n", who, msg.c_str());
    std::string ignored;
    proto::send_error(out_fd, code, msg, ignored);
    return 1;
}

// ---------------------------------------------------------------------------
// Line reader over a raw fd: handles partial reads, EINTR, a last line
// without '\n', and arbitrarily long lines.
// ---------------------------------------------------------------------------
class LineReader {
public:
    explicit LineReader(int fd) : fd_(fd), buf_(1 << 16) {}
    // 1 = a line was produced, 0 = clean EOF, -1 = read error (errno set)
    int next(std::string& line) {
        line.clear();
        bool partial = false;
        for (;;) {
            if (pos_ == len_) {
                if (eof_) return partial ? 1 : 0;
                ssize_t r = ::read(fd_, buf_.data(), buf_.size());
                if (r < 0) {
                    if (errno == EINTR) continue;
                    return -1;
                }
                if (r == 0) {
                    eof_ = true;
                    continue;
                }
                pos_ = 0;
                len_ = static_cast<std::size_t>(r);
            }
            const char* start = buf_.data() + pos_;
            const void* nl = std::memchr(start, '\n', len_ - pos_);
            if (nl != nullptr) {
                const std::size_t n = static_cast<std::size_t>(static_cast<const char*>(nl) - start);
                line.append(start, n);
                pos_ += n + 1;
                return 1;
            }
            line.append(start, len_ - pos_);
            partial = true;
            pos_ = len_;
        }
    }

private:
    int fd_;
    std::vector<char> buf_;
    std::size_t pos_ = 0, len_ = 0;
    bool eof_ = false;
};

// ---------------------------------------------------------------------------
int stage1_body(int path_fd, int out_fd) {
    std::string err;
    proto::Frame f;
    proto::IoResult r = proto::recv_frame(path_fd, f, err);
    if (r != proto::IoResult::Ok)
        return fail_down("stage1", out_fd, proto::kErrProtocol, "cannot receive input path: " + err);
    if (f.type != proto::MsgType::Path)
        return fail_down("stage1", out_fd, proto::kErrProtocol, "first message is not a Path message");
    std::string path;
    if (!proto::decode_path(f.payload, path, err))
        return fail_down("stage1", out_fd, proto::kErrProtocol, "bad Path message: " + err);

    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return fail_down("stage1", out_fd, proto::kErrIo, errno_text("cannot open '" + path + "'"));

    LineReader reader(fd);
    std::string line;
    std::vector<double> values;
    std::uint64_t physical_line = 0, sequence = 0;
    for (;;) {
        int rc = reader.next(line);
        if (rc < 0) {
            std::string m = errno_text("read error near line " + std::to_string(physical_line + 1));
            ::close(fd);
            return fail_down("stage1", out_fd, proto::kErrIo, m);
        }
        if (rc == 0) break;
        ++physical_line;  // blank lines count here but get no sequence number
        if (!num::parse_line(line, values, err)) {
            ::close(fd);
            return fail_down("stage1", out_fd, proto::kErrInput,
                             "line " + std::to_string(physical_line) + ": " + err);
        }
        if (values.empty()) continue;

        proto::ArrayMsg msg;
        msg.sequence = sequence;
        msg.mask = num::detect_outliers(values);  // values are NOT modified or reordered
        msg.values = values;
        if (!proto::send_array(out_fd, msg, err)) {
            std::fprintf(stderr, "stage1: %s\n", err.c_str());
            ::close(fd);
            return 1;  // downstream is gone: nobody left to tell
        }
        ++sequence;
    }
    ::close(fd);
    if (!proto::send_done(out_fd, sequence, err)) {
        std::fprintf(stderr, "stage1: %s\n", err.c_str());
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
int stage2_body(int in_fd, int out_fd) {
    std::string err;
    proto::Frame f;
    std::uint64_t expected = 0;
    for (;;) {
        proto::IoResult r = proto::recv_frame(in_fd, f, err);
        if (r == proto::IoResult::CleanEof)
            return fail_down("stage2", out_fd, proto::kErrProtocol, "stage 1 closed the pipe without a Done message");
        if (r != proto::IoResult::Ok)
            return fail_down("stage2", out_fd, proto::kErrProtocol, "receive failed: " + err);

        switch (f.type) {
            case proto::MsgType::Array: {
                proto::ArrayMsg m;
                if (!proto::decode_array(f.payload, m, err))
                    return fail_down("stage2", out_fd, proto::kErrProtocol, "bad Array message: " + err);
                if (m.sequence != expected)
                    return fail_down("stage2", out_fd, proto::kErrProtocol,
                                     "rows out of order: expected " + std::to_string(expected) + ", got " +
                                         std::to_string(m.sequence));
                std::vector<double> y;
                if (!num::normalize_minmax(m.values, y, err))  // Min/Max over ALL samples, outliers included
                    return fail_down("stage2", out_fd, proto::kErrInternal,
                                     "row " + std::to_string(m.sequence) + ": " + err);
                m.values = std::move(y);  // mask is forwarded untouched
                if (!proto::send_array(out_fd, m, err)) {
                    std::fprintf(stderr, "stage2: %s\n", err.c_str());
                    return 1;
                }
                ++expected;
                break;
            }
            case proto::MsgType::Done: {
                std::uint64_t total = 0;
                if (!proto::decode_done(f.payload, total, err))
                    return fail_down("stage2", out_fd, proto::kErrProtocol, "bad Done message: " + err);
                if (total != expected)
                    return fail_down("stage2", out_fd, proto::kErrProtocol,
                                     "Done says " + std::to_string(total) + " rows but " +
                                         std::to_string(expected) + " arrived");
                // after Done the stream must end (this also proves stage 1 released its write end)
                if (proto::recv_frame(in_fd, f, err) != proto::IoResult::CleanEof)
                    return fail_down("stage2", out_fd, proto::kErrProtocol, "unexpected data after Done");
                if (!proto::send_done(out_fd, total, err)) {
                    std::fprintf(stderr, "stage2: %s\n", err.c_str());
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
                proto::send_error(out_fd, e.code, e.text, ignored);  // forward as is
                return 1;
            }
            default:
                return fail_down("stage2", out_fd, proto::kErrProtocol, "unexpected message type from stage 1");
        }
    }
}

}  // namespace

// Public entry points: always release BOTH descriptors before returning, so the
// neighbours see EOF as soon as this stage is finished.
int run_stage1(int path_read_fd, int to_stage2_fd) {
    int rc = stage1_body(path_read_fd, to_stage2_fd);
    ::close(path_read_fd);
    ::close(to_stage2_fd);
    return rc;
}

int run_stage2(int from_stage1_fd, int to_stage3_fd) {
    int rc = stage2_body(from_stage1_fd, to_stage3_fd);
    ::close(from_stage1_fd);
    ::close(to_stage3_fd);
    return rc;
}
