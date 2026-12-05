#include "cli.hpp"

namespace cli {

namespace {

bool fail(std::string& err, const std::string& msg) {
    err = msg;
    return false;
}

// Parses a string made ONLY of decimal digits. Values above 10^9 are reported
// as "out of range" without overflowing (so a 30-digit string cannot wrap).
bool parse_uint(const char* s, const char* name, unsigned long long lo, unsigned long long hi,
                unsigned long long& out, std::string& err) {
    if (s == nullptr || *s == '\0') return fail(err, std::string(name) + " is empty");
    unsigned long long v = 0;
    bool too_big = false;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9')
            return fail(err, std::string(name) + " must be a positive decimal integer, got '" + s + "'");
        if (!too_big) {
            v = v * 10 + static_cast<unsigned long long>(*p - '0');
            if (v > 1000000000ull) too_big = true;
        }
    }
    if (too_big || v < lo || v > hi)
        return fail(err, std::string(name) + " must be in [" + std::to_string(lo) + ", " +
                             std::to_string(hi) + "], got '" + s + "'");
    out = v;
    return true;
}

}  // namespace

bool parse_args(int argc, char* const argv[], Config& cfg, std::string& err) {
    if (argc < 2 || argc > 4)
        return fail(err, "expected 1 to 3 arguments, got " + std::to_string(argc < 1 ? 0 : argc - 1));
    if (argv[1] == nullptr || argv[1][0] == '\0') return fail(err, "input path is empty");
    Config c;  // defaults: W = 44100, C = 4
    c.input_path = argv[1];
    unsigned long long v = 0;
    if (argc >= 3) {
        if (!parse_uint(argv[2], "window size W", kMinWindow, kMaxWindow, v, err)) return false;
        c.window = static_cast<std::size_t>(v);
    }
    if (argc == 4) {
        if (!parse_uint(argv[3], "worker limit C", kMinWorkers, kMaxWorkers, v, err)) return false;
        c.workers = static_cast<unsigned>(v);
    }
    cfg = c;
    return true;
}

const char* usage() {
    return "usage: os_project2 <input-file> [window-size W (2..44100) [max-workers C (1..4)]]\n";
}

}  // namespace cli
