#include "protocol.hpp"

#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>

namespace proto {

static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559,
              "protocol assumes IEEE-754 binary64 doubles");

namespace {

bool fail(std::string& err, const std::string& msg) {
    err = msg;
    return false;
}

std::string errno_text(const char* what) {
    return std::string(what) + ": " + std::strerror(errno);
}

// ---- little-endian serialisation helpers -----------------------------------
class Writer {
public:
    std::vector<std::uint8_t> buf;
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }
    void f64(double d) {
        std::uint64_t bits;
        std::memcpy(&bits, &d, sizeof bits);
        u64(bits);
    }
    void bytes(const void* p, std::size_t n) {
        const auto* q = static_cast<const std::uint8_t*>(p);
        buf.insert(buf.end(), q, q + n);
    }
};

class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& v) : p_(v.data()), n_(v.size()) {}
    std::size_t remaining() const { return n_ - pos_; }
    bool u32(std::uint32_t& v) {
        if (remaining() < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p_[pos_ + i]) << (8 * i);
        pos_ += 4;
        return true;
    }
    bool u64(std::uint64_t& v) {
        if (remaining() < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p_[pos_ + i]) << (8 * i);
        pos_ += 8;
        return true;
    }
    bool f64(double& d) {
        std::uint64_t bits;
        if (!u64(bits)) return false;
        std::memcpy(&d, &bits, sizeof d);
        return true;
    }
    bool byte(std::uint8_t& b) {
        if (remaining() < 1) return false;
        b = p_[pos_++];
        return true;
    }
    bool bytes(void* out, std::size_t n) {
        if (remaining() < n) return false;
        std::memcpy(out, p_ + pos_, n);
        pos_ += n;
        return true;
    }

private:
    const std::uint8_t* p_;
    std::size_t n_;
    std::size_t pos_ = 0;
};

std::uint32_t get_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool valid_type(std::uint32_t t) { return t >= 1 && t <= 6; }

// reads `count` finite doubles
bool read_doubles(Reader& r, std::size_t count, std::vector<double>& out, std::string& err) {
    out.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!r.f64(out[i])) return fail(err, "truncated payload while reading values");
        if (!std::isfinite(out[i])) return fail(err, "non-finite value in message");
    }
    return true;
}

}  // namespace

// ============================================================================
//  low level I/O
// ============================================================================
IoResult read_full(int fd, void* buf, std::size_t n) {
    auto* p = static_cast<std::uint8_t*>(buf);
    std::size_t done = 0;
    while (done < n) {
        ssize_t r = ::read(fd, p + done, n - done);
        if (r > 0) {
            done += static_cast<std::size_t>(r);
            continue;
        }
        if (r == 0) return done == 0 ? IoResult::CleanEof : IoResult::Truncated;
        if (errno == EINTR) continue;  // interrupted by a signal: retry
        return IoResult::Error;        // errno describes the failure
    }
    return IoResult::Ok;
}

bool write_full(int fd, const void* buf, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(buf);
    std::size_t done = 0;
    while (done < n) {
        ssize_t w = ::write(fd, p + done, n - done);
        if (w > 0) {
            done += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w == 0) errno = EIO;  // write() made no progress: avoid spinning
        return false;             // errno set (EPIPE, EBADF, ...)
    }
    return true;
}

// ============================================================================
//  frames
// ============================================================================
std::vector<std::uint8_t> build_frame(MsgType type, const std::vector<std::uint8_t>& payload) {
    Writer w;
    w.buf.reserve(kHeaderSize + payload.size());
    w.u32(kMagic);
    w.u32(static_cast<std::uint32_t>(type));
    w.u32(static_cast<std::uint32_t>(payload.size()));
    w.bytes(payload.data(), payload.size());
    return std::move(w.buf);
}

bool send_frame(int fd, MsgType type, const std::vector<std::uint8_t>& payload, std::string& err) {
    if (payload.size() > kMaxPayload) return fail(err, "payload too large to send");
    Writer h;
    h.u32(kMagic);
    h.u32(static_cast<std::uint32_t>(type));
    h.u32(static_cast<std::uint32_t>(payload.size()));
    if (!write_full(fd, h.buf.data(), h.buf.size())) return fail(err, errno_text("write(header) failed"));
    if (!payload.empty() && !write_full(fd, payload.data(), payload.size()))
        return fail(err, errno_text("write(payload) failed"));
    return true;
}

IoResult recv_frame(int fd, Frame& frame, std::string& err) {
    std::uint8_t hdr[kHeaderSize];
    IoResult r = read_full(fd, hdr, sizeof hdr);
    if (r == IoResult::CleanEof) {
        err = "EOF before message header";
        return r;
    }
    if (r == IoResult::Truncated) {
        err = "premature EOF inside message header";
        return r;
    }
    if (r == IoResult::Error) {
        err = errno_text("read(header) failed");
        return r;
    }

    const std::uint32_t magic = get_u32(hdr);
    const std::uint32_t type = get_u32(hdr + 4);
    const std::uint32_t len = get_u32(hdr + 8);
    if (magic != kMagic) {
        err = "bad magic number (stream out of sync or corrupted)";
        return IoResult::Error;
    }
    if (!valid_type(type)) {
        err = "unknown message type " + std::to_string(type);
        return IoResult::Error;
    }
    if (len > kMaxPayload) {  // checked BEFORE allocating anything
        err = "invalid payload length " + std::to_string(len);
        return IoResult::Error;
    }

    frame.type = static_cast<MsgType>(type);
    frame.payload.assign(len, 0);
    if (len == 0) return IoResult::Ok;

    r = read_full(fd, frame.payload.data(), len);
    if (r == IoResult::Ok) return r;
    if (r == IoResult::Error) {
        err = errno_text("read(payload) failed");
        return r;
    }
    err = "premature EOF inside message payload";  // CleanEof here is also truncation
    return IoResult::Truncated;
}

// ============================================================================
//  Path
// ============================================================================
bool encode_path(const std::string& path, std::vector<std::uint8_t>& out, std::string& err) {
    if (path.empty()) return fail(err, "empty path");
    if (path.size() > kMaxPathLen) return fail(err, "path too long");
    if (path.find('\0') != std::string::npos) return fail(err, "path contains NUL byte");
    Writer w;
    w.u32(static_cast<std::uint32_t>(path.size()));
    w.bytes(path.data(), path.size());
    out = std::move(w.buf);
    return true;
}

bool decode_path(const std::vector<std::uint8_t>& in, std::string& path, std::string& err) {
    Reader r(in);
    std::uint32_t len;
    if (!r.u32(len)) return fail(err, "path message too short");
    if (len == 0 || len > kMaxPathLen) return fail(err, "invalid path length");
    if (r.remaining() != len) return fail(err, "path length does not match payload size");
    std::string s(len, '\0');
    r.bytes(&s[0], len);
    if (s.find('\0') != std::string::npos) return fail(err, "path contains NUL byte");
    path = std::move(s);
    return true;
}

// ============================================================================
//  Array (+ outlier mask)
// ============================================================================
bool encode_array(const ArrayMsg& m, std::vector<std::uint8_t>& out, std::string& err) {
    const std::size_t n = m.values.size();
    if (n == 0 || n > kMaxSamples) return fail(err, "array length out of range");
    if (m.mask.size() != n) return fail(err, "mask length differs from array length");
    for (std::uint8_t b : m.mask)
        if (b > 1) return fail(err, "mask entry is not 0/1");
    Writer w;
    w.buf.reserve(12 + n * 9);
    w.u64(m.sequence);
    w.u32(static_cast<std::uint32_t>(n));
    for (double v : m.values) w.f64(v);
    w.bytes(m.mask.data(), n);
    out = std::move(w.buf);
    return true;
}

bool decode_array(const std::vector<std::uint8_t>& in, ArrayMsg& m, std::string& err) {
    Reader r(in);
    std::uint64_t seq;
    std::uint32_t n;
    if (!r.u64(seq) || !r.u32(n)) return fail(err, "array message too short");
    if (n == 0 || n > kMaxSamples) return fail(err, "array length out of range");
    if (r.remaining() != static_cast<std::size_t>(n) * 9)  // n*8 values + n mask bytes
        return fail(err, "array payload size does not match element count");
    ArrayMsg tmp;
    tmp.sequence = seq;
    if (!read_doubles(r, n, tmp.values, err)) return false;
    tmp.mask.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint8_t b = 0;
        r.byte(b);
        if (b > 1) return fail(err, "mask entry is not 0/1");
        tmp.mask[i] = b;
    }
    m = std::move(tmp);
    return true;
}

// ============================================================================
//  Worker reply
// ============================================================================
bool encode_worker_reply(const WorkerReply& m, std::vector<std::uint8_t>& out, std::string& err) {
    const std::size_t n = m.values.size();
    if (n == 0 || n > kMaxSamples) return fail(err, "worker reply length out of range");
    Writer w;
    w.buf.reserve(8 + n * 8);
    w.u32(m.window_id);
    w.u32(static_cast<std::uint32_t>(n));
    for (double v : m.values) w.f64(v);
    out = std::move(w.buf);
    return true;
}

bool decode_worker_reply(const std::vector<std::uint8_t>& in, WorkerReply& m, std::string& err) {
    Reader r(in);
    std::uint32_t wid, n;
    if (!r.u32(wid) || !r.u32(n)) return fail(err, "worker reply too short");
    if (n == 0 || n > kMaxSamples) return fail(err, "worker reply length out of range");
    if (r.remaining() != static_cast<std::size_t>(n) * 8)
        return fail(err, "worker reply size does not match element count");
    WorkerReply tmp;
    tmp.window_id = wid;
    if (!read_doubles(r, n, tmp.values, err)) return false;
    m = std::move(tmp);
    return true;
}

// ============================================================================
//  Row result (ordered chunks)
// ============================================================================
bool encode_row_result(const RowResult& m, std::vector<std::uint8_t>& out, std::string& err) {
    if (m.chunks.size() > kMaxSamples / 2) return fail(err, "too many chunks");
    std::size_t total = 0;
    for (const auto& c : m.chunks) {
        if (c.empty()) return fail(err, "empty chunk");
        total += c.size();
        if (total > kMaxSamples) return fail(err, "row result holds more than kMaxSamples values");
    }
    Writer w;
    w.buf.reserve(12 + m.chunks.size() * 8 + total * 8);
    w.u64(m.sequence);
    w.u32(static_cast<std::uint32_t>(m.chunks.size()));
    for (std::size_t j = 0; j < m.chunks.size(); ++j) {
        w.u32(static_cast<std::uint32_t>(j));  // window id == position
        w.u32(static_cast<std::uint32_t>(m.chunks[j].size()));
        for (double v : m.chunks[j]) w.f64(v);
    }
    out = std::move(w.buf);
    return true;
}

bool decode_row_result(const std::vector<std::uint8_t>& in, RowResult& m, std::string& err) {
    Reader r(in);
    std::uint64_t seq;
    std::uint32_t chunk_count;
    if (!r.u64(seq) || !r.u32(chunk_count)) return fail(err, "row result too short");
    if (chunk_count > kMaxSamples / 2) return fail(err, "too many chunks");
    // every chunk needs at least a 8-byte sub-header + one 8-byte value
    if (static_cast<std::size_t>(chunk_count) * 16 > r.remaining())
        return fail(err, "row result shorter than its chunk count implies");
    RowResult tmp;
    tmp.sequence = seq;
    tmp.chunks.resize(chunk_count);
    std::size_t total = 0;
    for (std::uint32_t j = 0; j < chunk_count; ++j) {
        std::uint32_t wid, cnt;
        if (!r.u32(wid) || !r.u32(cnt)) return fail(err, "truncated chunk header");
        if (wid != j) return fail(err, "chunks are not in window order");
        if (cnt == 0 || cnt > kMaxSamples) return fail(err, "chunk length out of range");
        total += cnt;
        if (total > kMaxSamples) return fail(err, "row result holds more than kMaxSamples values");
        if (r.remaining() < static_cast<std::size_t>(cnt) * 8) return fail(err, "truncated chunk data");
        if (!read_doubles(r, cnt, tmp.chunks[j], err)) return false;
    }
    if (r.remaining() != 0) return fail(err, "trailing bytes after row result");
    m = std::move(tmp);
    return true;
}

// ============================================================================
//  Done / Error
// ============================================================================
bool encode_done(std::uint64_t total_rows, std::vector<std::uint8_t>& out) {
    Writer w;
    w.u64(total_rows);
    out = std::move(w.buf);
    return true;
}

bool decode_done(const std::vector<std::uint8_t>& in, std::uint64_t& total_rows, std::string& err) {
    Reader r(in);
    std::uint64_t v;
    if (in.size() != 8 || !r.u64(v)) return fail(err, "done message must be exactly 8 bytes");
    total_rows = v;
    return true;
}

bool encode_error(const ErrorMsg& m, std::vector<std::uint8_t>& out) {
    const std::size_t len = m.text.size() < kMaxErrorText ? m.text.size() : kMaxErrorText;
    Writer w;
    w.u32(m.code);
    w.u32(static_cast<std::uint32_t>(len));
    w.bytes(m.text.data(), len);
    out = std::move(w.buf);
    return true;
}

bool decode_error(const std::vector<std::uint8_t>& in, ErrorMsg& m, std::string& err) {
    Reader r(in);
    std::uint32_t code, len;
    if (!r.u32(code) || !r.u32(len)) return fail(err, "error message too short");
    if (len > kMaxErrorText) return fail(err, "error text too long");
    if (r.remaining() != len) return fail(err, "error text length does not match payload size");
    std::string s(len, '\0');
    if (len > 0) r.bytes(&s[0], len);
    m.code = code;
    m.text = std::move(s);
    return true;
}

// ============================================================================
//  convenience senders
// ============================================================================
bool send_path(int fd, const std::string& path, std::string& err) {
    std::vector<std::uint8_t> p;
    return encode_path(path, p, err) && send_frame(fd, MsgType::Path, p, err);
}
bool send_array(int fd, const ArrayMsg& m, std::string& err) {
    std::vector<std::uint8_t> p;
    return encode_array(m, p, err) && send_frame(fd, MsgType::Array, p, err);
}
bool send_worker_reply(int fd, const WorkerReply& m, std::string& err) {
    std::vector<std::uint8_t> p;
    return encode_worker_reply(m, p, err) && send_frame(fd, MsgType::WorkerReply, p, err);
}
bool send_row_result(int fd, const RowResult& m, std::string& err) {
    std::vector<std::uint8_t> p;
    return encode_row_result(m, p, err) && send_frame(fd, MsgType::RowResult, p, err);
}
bool send_done(int fd, std::uint64_t total_rows, std::string& err) {
    std::vector<std::uint8_t> p;
    encode_done(total_rows, p);
    return send_frame(fd, MsgType::Done, p, err);
}
bool send_error(int fd, std::uint32_t code, const std::string& text, std::string& err) {
    std::vector<std::uint8_t> p;
    ErrorMsg m;
    m.code = code;
    m.text = text;
    encode_error(m, p);
    return send_frame(fd, MsgType::Error, p, err);
}

}  // namespace proto
