#pragma once
// Pure numeric / parsing functions of the project. They do NO I/O and know
// nothing about processes or pipes, so they can be unit-tested directly.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace num {

constexpr std::size_t kMaxSamples = 100000;  // samples per row
constexpr double kMaxAbs = 1e100;            // |value| limit of an input token
constexpr double kClampEps = 1e-12;          // tolerated rounding excursion of y

// Parses ONE token. It must match
//   [+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)([eE][+-]?[0-9]+)?
// completely; the converted value must be finite, |v| <= 1e100 and strtod must
// not report ERANGE (overflow/underflow). Rejects inf, nan, hex, "10x", ...
bool parse_token(const std::string& tok, double& out, std::string& err);

// Splits `line` on spaces/tabs and parses every token.
// A blank (or whitespace-only) line yields an empty vector and returns true.
// More than kMaxSamples tokens => false.
bool parse_line(const std::string& line, std::vector<double>& out, std::string& err);

// Stage 1: percentile outlier mask (0 = healthy, 1 = outlier). n < 50 => all 0.
//   lower_index = (n-1)/50, upper_index = (49*(n-1)+49)/50 (integer division)
//   x[i] < s[lower] or x[i] > s[upper]  => outlier (equality is healthy).
std::vector<std::uint8_t> detect_outliers(const std::vector<double>& x);

// Stage 2: Min-Max over ALL samples (outliers and the incomplete tail included).
// a == b => all zeros. Values within kClampEps outside [0,1] are clamped;
// anything further (or non-finite) is a computation error => false.
bool normalize_minmax(const std::vector<double>& x, std::vector<double>& y, std::string& err);

// Stage 3 / worker: repairs one window of `w` samples.
// Every outlier becomes the mean of its nearest healthy left and right
// neighbour INSIDE the window (one neighbour => its value, none => 0).
// Always uses the ORIGINAL values/mask (an already repaired outlier is never
// used as a neighbour). Healthy samples are unchanged.
std::vector<double> repair_window(const double* values, const std::uint8_t* mask, std::size_t w);

// Number of complete windows: n / W.
inline std::size_t window_count(std::size_t n, std::size_t w) { return n / w; }

}  // namespace num
