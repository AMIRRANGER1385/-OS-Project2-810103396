// Unit tests for command-line parsing (src/cli.cpp).
#include "cli.hpp"

#include <cstdio>
#include <string>
#include <vector>

static int g_failed = 0, g_checks = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

static bool run(std::vector<std::string> args, cli::Config& cfg) {
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(&a[0]);
    std::string err;
    return cli::parse_args(static_cast<int>(argv.size()), argv.data(), cfg, err);
}

int main() {
    cli::Config c;
    CHECK(run({"prog", "in.txt"}, c) && c.input_path == "in.txt" && c.window == 44100 && c.workers == 4);
    CHECK(run({"prog", "in.txt", "10000"}, c) && c.window == 10000 && c.workers == 4);  // only W given
    CHECK(run({"prog", "in.txt", "10000", "2"}, c) && c.window == 10000 && c.workers == 2);
    CHECK(run({"prog", "dir/in.txt", "2", "1"}, c) && c.window == 2 && c.workers == 1);
    CHECK(run({"prog", "x", "44100", "4"}, c) && c.window == 44100 && c.workers == 4);
    CHECK(run({"prog", "x", "0007", "03"}, c) && c.window == 7 && c.workers == 3);  // leading zeros are decimal

    // wrong argument counts
    CHECK(!run({"prog"}, c));
    CHECK(!run({"prog", "a", "4", "2", "extra"}, c));
    // empty path
    CHECK(!run({"prog", ""}, c));
    // W out of range / malformed
    for (const char* w : {"0", "1", "44101", "-5", "+5", "4.5", "1e3", " 5", "5 ", "abc", "", "0x10",
                          "99999999999999999999999999"})
        CHECK(!run({"prog", "x", w}, c));
    // C out of range / malformed
    for (const char* k : {"0", "5", "-1", "+2", "2.0", "two", "", "99999999999999999999999999"})
        CHECK(!run({"prog", "x", "10", k}, c));

    // a failed parse must not clobber a previously valid config
    cli::Config keep;
    keep.input_path = "keep";
    keep.window = 9;
    CHECK(!run({"prog", "x", "1"}, keep) && keep.input_path == "keep" && keep.window == 9);

    std::printf("cli: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
