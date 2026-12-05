#pragma once
// Command-line handling:  ./os_project2 <input> [W [C]]
#include <cstddef>
#include <string>

namespace cli {

constexpr std::size_t kDefaultWindow = 44100;
constexpr std::size_t kMinWindow = 2;
constexpr std::size_t kMaxWindow = 44100;
constexpr unsigned kDefaultWorkers = 4;
constexpr unsigned kMinWorkers = 1;
constexpr unsigned kMaxWorkers = 4;

struct Config {
    std::string input_path;
    std::size_t window = kDefaultWindow;   // W
    unsigned workers = kDefaultWorkers;    // C
};

// argv[0] is the program name. Accepts exactly 1, 2 or 3 arguments after it.
// W and C must be plain positive decimal integers (digits only: no sign, no
// blanks, no decimal point, no exponent) inside their allowed range.
bool parse_args(int argc, char* const argv[], Config& cfg, std::string& err);

const char* usage();

}  // namespace cli
