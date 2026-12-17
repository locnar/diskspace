#include "util.h"

#include <cctype>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <vector>

std::string format_size(uint64_t bytes, const Options& opt)
{
    if (opt.format == SizeFormat::Raw) {
        uint64_t bs = opt.block_size ? opt.block_size : 1;
        return std::to_string(bytes / bs + (bytes % bs ? 1 : 0));
    }

    const bool si = opt.format == SizeFormat::SI;
    const unsigned base = si ? 1000 : 1024;
    auto unit_char = [si](int u) { return u == 0 && si ? 'k' : "KMGTPE"[u]; };
    if (bytes < base)
        return std::to_string(bytes);

    // Integer arithmetic so rounding up matches du exactly at unit boundaries.
    uint64_t unit = base;
    int u = 0;
    while (u < 5 && bytes / unit >= base) {
        unit *= base;
        ++u;
    }

    char buf[32];
    const uint64_t whole = bytes / unit, rem = bytes % unit;
    const uint64_t tenths = whole * 10 + (rem * 10 + unit - 1) / unit;
    if (tenths < 100) {
        std::snprintf(buf, sizeof buf, "%u.%u%c", static_cast<unsigned>(tenths / 10),
                      static_cast<unsigned>(tenths % 10), unit_char(u));
        return buf;
    }
    const uint64_t up = whole + (rem ? 1 : 0);
    if (up >= base && u < 5)
        std::snprintf(buf, sizeof buf, "1.0%c", unit_char(u + 1));
    else
        std::snprintf(buf, sizeof buf, "%llu%c", static_cast<unsigned long long>(up), unit_char(u));
    return buf;
}

std::string format_block_size(uint64_t bytes)
{
    static const char units[] = "KMGTPE";
    if (bytes == 0)
        return "0";
    int u = -1;
    while (u < 5 && bytes % 1024 == 0) {
        bytes /= 1024;
        ++u;
    }
    return std::to_string(bytes) + (u >= 0 ? std::string(1, units[u]) : std::string());
}

std::string format_count(uint64_t n)
{
    std::string digits = std::to_string(n);
    std::string out;
    int lead = static_cast<int>(digits.size()) % 3;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (static_cast<int>(i) - lead) % 3 == 0)
            out += ',';
        out += digits[i];
    }
    return out;
}

std::string format_time(time_t t)
{
    struct tm tm;
    char buf[32];
    if (!localtime_r(&t, &tm) || !std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm))
        return "?";
    return buf;
}

bool parse_size(const std::string& text, int64_t& out)
{
    size_t i = 0;
    bool neg = false;
    if (i < text.size() && (text[i] == '-' || text[i] == '+'))
        neg = text[i++] == '-';

    uint64_t n = 0;
    bool have_digits = false;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
        uint64_t d = text[i++] - '0';
        if (n > (std::numeric_limits<uint64_t>::max() - d) / 10)
            return false;
        n = n * 10 + d;
        have_digits = true;
    }

    uint64_t mult = 1;
    std::string suffix = text.substr(i);
    if (!suffix.empty()) {
        static const std::string units = "KMGTPE";
        auto pos = units.find(static_cast<char>(std::toupper(static_cast<unsigned char>(suffix[0]))));
        if (pos == std::string::npos)
            return false;
        std::string rest = suffix.substr(1);
        uint64_t base;
        if (rest.empty() || rest == "iB")
            base = 1024;
        else if (rest == "B")
            base = 1000;
        else
            return false;
        for (size_t k = 0; k <= pos; ++k)
            mult *= base;
        if (!have_digits)
            n = 1;
    } else if (!have_digits) {
        return false;
    }

    if (n > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / mult)
        return false;
    int64_t v = static_cast<int64_t>(n * mult);
    out = neg ? -v : v;
    return true;
}

namespace {

struct Glyph {
    size_t off, len;
    int width;
    bool bad;
};

std::vector<Glyph> split_glyphs(const std::string& s)
{
    std::vector<Glyph> out;
    std::mbstate_t st{};
    size_t i = 0;
    while (i < s.size()) {
        wchar_t wc;
        size_t n = std::mbrtowc(&wc, s.data() + i, s.size() - i, &st);
        if (n == static_cast<size_t>(-1) || n == static_cast<size_t>(-2) || n == 0) {
            out.push_back({i, 1, 1, true});
            st = std::mbstate_t{};
            ++i;
            continue;
        }
        int w = wcwidth(wc);
        if (w < 0)
            out.push_back({i, n, 1, true});
        else
            out.push_back({i, n, w, false});
        i += n;
    }
    return out;
}

std::string join_glyphs(const std::string& s, const std::vector<Glyph>& g, size_t from, size_t to)
{
    std::string out;
    for (size_t k = from; k < to; ++k)
        out += g[k].bad ? std::string("?") : s.substr(g[k].off, g[k].len);
    return out;
}

} // namespace

std::string fit(const std::string& s, int width, bool keep_tail)
{
    if (width <= 0)
        return {};
    auto g = split_glyphs(s);
    int total = 0;
    for (const auto& x : g)
        total += x.width;
    if (total <= width)
        return join_glyphs(s, g, 0, g.size());

    const std::string ellipsis = width > 3 ? "..." : "";
    int avail = width - static_cast<int>(ellipsis.size());
    int used = 0;
    if (!keep_tail) {
        size_t k = 0;
        while (k < g.size() && used + g[k].width <= avail)
            used += g[k++].width;
        return join_glyphs(s, g, 0, k) + ellipsis;
    }
    size_t k = g.size();
    while (k > 0 && used + g[k - 1].width <= avail)
        used += g[--k].width;
    return ellipsis + join_glyphs(s, g, k, g.size());
}

int display_width(const std::string& s)
{
    int total = 0;
    for (const auto& g : split_glyphs(s))
        total += g.width;
    return total;
}
