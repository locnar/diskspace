#pragma once

#include "options.h"

#include <cstdint>
#include <ctime>
#include <string>

std::string format_size(uint64_t bytes, const Options& opt);
std::string format_block_size(uint64_t bytes);
std::string format_count(uint64_t n);
std::string format_time(time_t t);

// Accepts an optional sign, a number and a du-style suffix: K, M, G, T, P, E
// (powers of 1024, optionally followed by "iB") or KB, MB, ... (powers of 1000).
bool parse_size(const std::string& text, int64_t& out);

// Truncates to at most `width` terminal columns, replacing invalid or
// non-printable characters with '?'. keep_tail elides the start instead of the end.
std::string fit(const std::string& s, int width, bool keep_tail = false);
int display_width(const std::string& s);
