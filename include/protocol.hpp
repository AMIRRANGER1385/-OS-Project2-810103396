#pragma once
// ============================================================================
//  Inter-process communication protocol (binary, length-prefixed frames)
// ----------------------------------------------------------------------------
//  A pipe is a BYTE STREAM: it does not preserve message boundaries. Every
//  logical message is therefore wrapped in a frame:
//
//      +---------+---------+-------------+------------------+
//      | magic   | type    | payload_len | payload          |
//      | u32 LE  | u32 LE  | u32 LE      | payload_len bytes|
//      +---------+---------+-------------+------------------+
//        <------------- 12 bytes ------->
//
//  All integers are little-endian; doubles are IEEE-754 binary64 sent as the
//  u64 bit pattern (little-endian). Memory addresses, std::vector or
//  std::string objects are NEVER sent -- only their content.
//
//  Payloads (all integers LE):
//    Path        (1): u32 len | len bytes of path (no NUL, 1..kMaxPathLen)
//    Array       (2): u64 sequence | u32 n | n x f64 values | n x u8 mask(0/1)
//    WorkerReply (3): u32 window_id | u32 count | count x f64 values
//    RowResult   (4): u64 sequence | u32 chunk_count |
//                     chunk_count x { u32 window_id | u32 count | count x f64 }
//    Done        (5): u64 total_rows
//    Error       (6): u32 code | u32 text_len | text bytes (<= kMaxErrorText)
//
//  Every decoder is strict: wrong length, trailing bytes, non-finite doubles,
//  mask values other than 0/1, window ids out of order, etc. are rejected.
//
//  NOTE: write_full() relies on the caller ignoring SIGPIPE
//  (signal(SIGPIPE, SIG_IGN)) so that a closed reader shows up as EPIPE.
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace proto {

// ----- limits ---------------------------------------------------------------
constexpr std::uint32_t kMagic = 0x3250534Fu;        // bytes 'O','S','P','2'
constexpr std::size_t kHeaderSize = 12;
constexpr std::size_t kMaxSamples = 100000;          // max numbers per row
constexpr std::size_t kMaxPathLen = 4096;
constexpr std::size_t kMaxErrorText = 512;
constexpr std::size_t kMaxPayload = 4u * 1024u * 1024u;  // 4 MiB hard cap

// ----- error codes carried by Error messages --------------------------------
enum ErrorCode : std::uint32_t {
    kErrInput = 1,     // invalid input data (bad token, row too long, ...)
    kErrProtocol = 2,  // malformed / unexpected message
    kErrIo = 3,        // read/write/open failure
    kErrWorker = 4,    // worker failed
    kErrInternal = 5   // anything else (fork, pipe, waitpid, ...)
};

// ----- low level I/O --------------------------------------------------------
enum class IoResult {
    Ok,         // everything requested was transferred
    CleanEof,   // EOF before the FIRST byte (normal end of stream at a boundary)
    Truncated,  // EOF after SOME bytes (premature EOF => protocol failure)
    Error       // read() failed, or the data violated the protocol (see err)
};

// Reads exactly n bytes. Handles partial reads and EINTR.
IoResult read_full(int fd, void* buf, std::size_t n);
// Writes exactly n bytes. Handles partial writes and EINTR.
// Returns false on failure with errno set (EPIPE if the reader is gone).
bool write_full(int fd, const void* buf, std::size_t n);

// ----- frames ---------------------------------------------------------------
enum class MsgType : std::uint32_t {
    Path = 1,
    Array = 2,
    WorkerReply = 3,
    RowResult = 4,
    Done = 5,
    Error = 6
};

struct Frame {
    MsgType type = MsgType::Path;
    std::vector<std::uint8_t> payload;
};

// header + payload as one byte vector (used by send_frame and by the tests)
std::vector<std::uint8_t> build_frame(MsgType type,
                                      const std::vector<std::uint8_t>& payload);
bool send_frame(int fd, MsgType type, const std::vector<std::uint8_t>& payload,
                std::string& err);
// CleanEof => the stream ended exactly between two frames.
// Truncated / Error => err describes what went wrong.
IoResult recv_frame(int fd, Frame& frame, std::string& err);

// ----- typed messages -------------------------------------------------------
struct ArrayMsg {
    std::uint64_t sequence = 0;
    std::vector<double> values;
    std::vector<std::uint8_t> mask;  // same length as values, 0 = ok, 1 = outlier
};

struct WorkerReply {
    std::uint32_t window_id = 0;
    std::vector<double> values;
};

struct RowResult {
    std::uint64_t sequence = 0;
    // chunks[j] holds the corrected values of window j (window id == index)
    std::vector<std::vector<double>> chunks;
};

struct ErrorMsg {
    std::uint32_t code = 0;
    std::string text;
};

// encode_*: validate + serialise a payload.  decode_*: strict parse.
// All return false and fill err on failure.
bool encode_path(const std::string& path, std::vector<std::uint8_t>& out, std::string& err);
bool decode_path(const std::vector<std::uint8_t>& in, std::string& path, std::string& err);

bool encode_array(const ArrayMsg& m, std::vector<std::uint8_t>& out, std::string& err);
bool decode_array(const std::vector<std::uint8_t>& in, ArrayMsg& m, std::string& err);

bool encode_worker_reply(const WorkerReply& m, std::vector<std::uint8_t>& out, std::string& err);
bool decode_worker_reply(const std::vector<std::uint8_t>& in, WorkerReply& m, std::string& err);

bool encode_row_result(const RowResult& m, std::vector<std::uint8_t>& out, std::string& err);
bool decode_row_result(const std::vector<std::uint8_t>& in, RowResult& m, std::string& err);

bool encode_done(std::uint64_t total_rows, std::vector<std::uint8_t>& out);
bool decode_done(const std::vector<std::uint8_t>& in, std::uint64_t& total_rows, std::string& err);

bool encode_error(const ErrorMsg& m, std::vector<std::uint8_t>& out);  // truncates text
bool decode_error(const std::vector<std::uint8_t>& in, ErrorMsg& m, std::string& err);

// ----- convenience senders (encode + send_frame) ----------------------------
bool send_path(int fd, const std::string& path, std::string& err);
bool send_array(int fd, const ArrayMsg& m, std::string& err);
bool send_worker_reply(int fd, const WorkerReply& m, std::string& err);
bool send_row_result(int fd, const RowResult& m, std::string& err);
bool send_done(int fd, std::uint64_t total_rows, std::string& err);
bool send_error(int fd, std::uint32_t code, const std::string& text, std::string& err);

}  // namespace proto
