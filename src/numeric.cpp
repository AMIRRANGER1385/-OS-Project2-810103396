#include "numeric.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace num {

namespace {
bool fail(std::string& err, const std::string& msg) {
    err = msg;
    return false;
}
bool is_digit(char c) { return c >= '0' && c <= '9'; }

// Hand-written check of the exact token grammar (strtod alone would also
// accept "inf", "nan", "0x1p3", leading blanks, ...).
bool matches_grammar(const std::string& t) {
    std::size_t i = 0, n = t.size();
    if (i < n && (t[i] == '+' || t[i] == '-')) ++i;
    std::size_t int_digits = 0, frac_digits = 0;
    while (i < n && is_digit(t[i])) { ++i; ++int_digits; }
    if (int_digits > 0) {
        if (i < n && t[i] == '.') {  // "12." and "12.5" are both fine
            ++i;
            while (i < n && is_digit(t[i])) ++i;
        }
    } else {
        if (i >= n || t[i] != '.') return false;
        ++i;
        while (i < n && is_digit(t[i])) { ++i; ++frac_digits; }
        if (frac_digits == 0) return false;  // "." alone / "+." are invalid
    }
    if (i < n && (t[i] == 'e' || t[i] == 'E')) {
        ++i;
        if (i < n && (t[i] == '+' || t[i] == '-')) ++i;
        std::size_t exp_digits = 0;
        while (i < n && is_digit(t[i])) { ++i; ++exp_digits; }
        if (exp_digits == 0) return false;
    }
    return i == n;
}
}  // namespace

bool parse_token(const std::string& tok, double& out, std::string& err) {
    if (tok.empty()) return fail(err, "empty token");
    if (!matches_grammar(tok)) return fail(err, "invalid numeric token '" + tok + "'");
    errno = 0;
    char* end = nullptr;
    const double v = std::strtod(tok.c_str(), &end);  // locale "C": program never calls setlocale
    if (end != tok.c_str() + tok.size()) return fail(err, "token not fully converted '" + tok + "'");
    if (errno == ERANGE) return fail(err, "overflow/underflow converting '" + tok + "'");
    if (!std::isfinite(v)) return fail(err, "non-finite value '" + tok + "'");
    if (std::fabs(v) > kMaxAbs) return fail(err, "value out of range (|x| > 1e100): '" + tok + "'");
    out = v;
    return true;
}

bool parse_line(const std::string& line, std::vector<double>& out, std::string& err) {
    out.clear();
    std::size_t i = 0, n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= n) break;
        std::size_t j = i;
        while (j < n && line[j] != ' ' && line[j] != '\t') ++j;
        if (out.size() >= kMaxSamples) return fail(err, "row has more than 100000 samples");
        double v;
        if (!parse_token(line.substr(i, j - i), v, err)) return false;
        out.push_back(v);
        i = j;
    }
    return true;
}

std::vector<std::uint8_t> detect_outliers(const std::vector<double>& x) {
    const std::size_t n = x.size();
    std::vector<std::uint8_t> mask(n, 0);
    if (n < 50) return mask;
    std::vector<double> s(x);  // sorted COPY: the original order is never touched
    std::sort(s.begin(), s.end());
    const std::size_t lower_index = (n - 1) / 50;
    const std::size_t upper_index = (49 * (n - 1) + 49) / 50;
    const double L = s[lower_index], U = s[upper_index];
    for (std::size_t i = 0; i < n; ++i) mask[i] = (x[i] < L || x[i] > U) ? 1 : 0;
    return mask;
}

bool normalize_minmax(const std::vector<double>& x, std::vector<double>& y, std::string& err) {
    y.assign(x.size(), 0.0);
    if (x.empty()) return true;
    const auto mm = std::minmax_element(x.begin(), x.end());
    const double a = *mm.first, b = *mm.second;
    if (a == b) return true;  // constant row => all zeros
    const double range = b - a;
    for (std::size_t i = 0; i < x.size(); ++i) {
        double v = (x[i] - a) / range;
        if (!std::isfinite(v)) return fail(err, "normalization produced a non-finite value");
        if (v < 0.0) {
            if (v < -kClampEps) return fail(err, "normalized value below 0 beyond tolerance");
            v = 0.0;
        } else if (v > 1.0) {
            if (v > 1.0 + kClampEps) return fail(err, "normalized value above 1 beyond tolerance");
            v = 1.0;
        }
        y[i] = v;
    }
    return true;
}

std::vector<double> repair_window(const double* values, const std::uint8_t* mask, std::size_t w) {
    std::vector<double> out(values, values + w);
    // nearest healthy index at or before / at or after each position (window-local)
    const std::size_t none = static_cast<std::size_t>(-1);
    std::vector<std::size_t> left(w, none), right(w, none);
    std::size_t last = none;
    for (std::size_t i = 0; i < w; ++i) {
        if (mask[i] == 0) last = i;
        left[i] = last;
    }
    last = none;
    for (std::size_t i = w; i-- > 0;) {
        if (mask[i] == 0) last = i;
        right[i] = last;
    }
    for (std::size_t i = 0; i < w; ++i) {
        if (mask[i] == 0) continue;  // healthy: unchanged
        const bool hl = left[i] != none, hr = right[i] != none;
        if (hl && hr) out[i] = (values[left[i]] + values[right[i]]) / 2.0;
        else if (hl) out[i] = values[left[i]];
        else if (hr) out[i] = values[right[i]];
        else out[i] = 0.0;
    }
    return out;
}

}  // namespace num
