// Unit tests for the pure numeric functions (src/numeric.cpp).
#include "numeric.hpp"

#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

using namespace num;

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

static void test_tokens() {
    double v;
    std::string err;
    const char* good[] = {"0", "-0.5", "+3", "1.", ".5", "-.5", "1.2e-3", "1E5", "1e+2", "007", "1e100", "-1e100", "0e0"};
    for (const char* g : good) CHECK(parse_token(g, v, err));
    CHECK(parse_token("-3e-1", v, err) && near(v, -0.3));
    CHECK(parse_token("1.2e-3", v, err) && near(v, 0.0012));
    const char* bad[] = {"", "Infinity", "inf", "NaN", "nan", "x0", "10x", "abc12", "1e", "e5", ".", "+", "-", "+.", "1.2.3",
                         "--1", "1e+", "0x10", "1,5", "1e101", "-1e101", "1e400", "1e-400", "1_0", "١٢"};
    for (const char* b : bad) CHECK(!parse_token(b, v, err));
}

static void test_lines() {
    std::vector<double> v;
    std::string err;
    CHECK(parse_line("", v, err) && v.empty());
    CHECK(parse_line(" \t  ", v, err) && v.empty());
    CHECK(parse_line("  1 \t 2.5   -3e0\t", v, err) && v.size() == 3 && v[0] == 1 && v[1] == 2.5 && v[2] == -3);
    CHECK(!parse_line("1 2 abc 4", v, err));
    std::string big;
    for (int i = 0; i < 100000; ++i) big += "1 ";
    CHECK(parse_line(big, v, err) && v.size() == 100000);
    big += "1";
    CHECK(!parse_line(big, v, err));  // 100001 samples
}

static std::vector<double> iota_d(std::size_t n) {
    std::vector<double> v(n);
    std::iota(v.begin(), v.end(), 0.0);
    return v;
}
static std::size_t count_ones(const std::vector<std::uint8_t>& m) {
    std::size_t c = 0;
    for (auto b : m) c += b;
    return c;
}

static void test_outliers() {
    // spec examples: 0..99 => only 0 and 99; 0..49 => none
    auto m = detect_outliers(iota_d(100));
    CHECK(m.size() == 100 && m[0] == 1 && m[99] == 1 && count_ones(m) == 2);
    CHECK(count_ones(detect_outliers(iota_d(50))) == 0);
    CHECK(count_ones(detect_outliers(iota_d(49))) == 0);  // n < 50
    CHECK(count_ones(detect_outliers(iota_d(1))) == 0);
    // n = 51: lower=(50)/50=1, upper=(49*50+49)/50=49 => x[0] and x[50] are outliers
    m = detect_outliers(iota_d(51));
    CHECK(m.size() == 51 && m[0] == 1 && m[50] == 1 && count_ones(m) == 2);
    // order preserved & input untouched: shuffled input keeps positions
    std::vector<double> x = iota_d(100);
    std::swap(x[0], x[57]);  // x[0]=57, x[57]=0
    std::vector<double> copy = x;
    m = detect_outliers(x);
    CHECK(x == copy && m[57] == 1 && m[0] == 0 && m[99] == 1 && count_ones(m) == 2);
    // ties on the thresholds are healthy
    std::vector<double> c(100, 5.0);
    CHECK(count_ones(detect_outliers(c)) == 0);
}

static void test_normalize() {
    std::vector<double> y;
    std::string err;
    CHECK(normalize_minmax({5, 5, 5, 5}, y, err) && y == std::vector<double>(4, 0.0));
    CHECK(normalize_minmax({-1, 0, 1}, y, err) && near(y[0], 0) && near(y[1], 0.5) && near(y[2], 1));
    CHECK(normalize_minmax({10, 20}, y, err) && y[0] == 0.0 && y[1] == 1.0);
    CHECK(normalize_minmax({-1e100, 1e100, 0}, y, err) && near(y[2], 0.5));
    CHECK(normalize_minmax({}, y, err) && y.empty());
}

static void test_repair() {
    // example straight from the project statement
    double v1[] = {0.10, 0.90, 0.80, 0.40};
    std::uint8_t m1[] = {0, 1, 1, 0};
    auto r = repair_window(v1, m1, 4);
    CHECK(near(r[0], 0.10) && near(r[1], 0.25) && near(r[2], 0.25) && near(r[3], 0.40));
    // only a right neighbour / only a left neighbour
    double v2[] = {9, 9, 0.4, 0.6};
    std::uint8_t m2[] = {1, 1, 0, 0};
    r = repair_window(v2, m2, 4);
    CHECK(near(r[0], 0.4) && near(r[1], 0.4) && near(r[2], 0.4) && near(r[3], 0.6));
    double v3[] = {0.3, 0.7, 9, 9};
    std::uint8_t m3[] = {0, 0, 1, 1};
    r = repair_window(v3, m3, 4);
    CHECK(near(r[2], 0.7) && near(r[3], 0.7));
    // no healthy sample at all => zeros
    double v4[] = {0.2, 0.8, 0.5};
    std::uint8_t m4[] = {1, 1, 1};
    r = repair_window(v4, m4, 3);
    CHECK(r == std::vector<double>(3, 0.0));
    // a repaired outlier is never a neighbour; healthy samples untouched
    double v5[] = {0.0, 5, 5, 5, 1.0};
    std::uint8_t m5[] = {0, 1, 1, 1, 0};
    r = repair_window(v5, m5, 5);
    CHECK(near(r[1], 0.5) && near(r[2], 0.5) && near(r[3], 0.5) && r[0] == 0.0 && r[4] == 1.0);
    // window isolation: the neighbouring window's healthy value must not leak in
    double both[] = {9, 9, 0.7, 0.7};
    std::uint8_t bm[] = {1, 1, 0, 0};
    r = repair_window(both, bm, 2);  // first window only (W=2)
    CHECK(r == std::vector<double>(2, 0.0));
}

static void test_windows() {
    CHECK(window_count(1, 44100) == 0 && window_count(44099, 44100) == 0);
    CHECK(window_count(44100, 44100) == 1 && window_count(44101, 44100) == 1);
    CHECK(window_count(88200, 44100) == 2 && window_count(100000, 44100) == 2);
}

int main() {
    test_tokens();
    test_lines();
    test_outliers();
    test_normalize();
    test_repair();
    test_windows();
    std::printf("numeric: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
