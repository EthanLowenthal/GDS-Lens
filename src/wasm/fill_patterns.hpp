// Fill patterns: the 1-bit stipples layer fills are drawn with.
//
// A pattern is a small bitmap (at most 32 x 32) tiled across the screen one
// bit per canvas pixel, so it stays a fixed on-screen texture at every zoom
// and its edges land on whole pixels rather than being blurred by
// anti-aliasing. The renderer uploads every pattern into one texture array
// (see upload_fill_patterns in renderer.cpp) and the fill shader looks its
// pixel up with texelFetch.
//
// The built-in set is drawn here from simple formulas and numbered to match
// the built-in pattern numbers a .lyp file's <dither-pattern> uses ("I0" to
// "I46"), so a .lyp that names one gets a pattern of the same kind: hatched,
// dotted, cross-hatched, a grid and so on. The bitmaps themselves are this
// project's own. A .lyp can also define patterns of its own as rows of '*'
// and '.' (<custom-dither-pattern>), referenced as "C0", "C1", ...; those are
// parsed by parse_pattern_rows.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fill_patterns {

constexpr int kMaxSize = 32;

struct Pattern {
    int width = 1;
    int height = 1;
    // Row-major, row 0 at the top (the order a .lyp lists its rows in); 1 =
    // drawn. Only the first width * height entries are used, at
    // bits[row * kMaxSize + column] -- the same layout as one layer of the
    // texture array, so uploading is a straight copy.
    std::array<uint8_t, kMaxSize * kMaxSize> bits{};
    bool at(int column, int row) const { return bits[row * kMaxSize + column] != 0; }
};

// The built-in set, indexed by its .lyp number: builtins()[5] is "I5".
const std::vector<Pattern>& builtins();

// The number of built-in patterns ("I0" .. "I<count - 1>").
int builtin_count();

// The patterns layers without a .lyp pattern cycle through. Light hatches
// and dots first, varied in direction and kind so that layers next to each
// other in the cycle look different at a glance.
int auto_pattern(uint32_t seed);

// Reads a custom pattern from its rows ('*' or '1' drawn, anything else not).
// False if there are no rows, more than kMaxSize of them, or any row is
// empty, longer than kMaxSize, or a different length from the first.
bool parse_pattern_rows(const std::vector<std::string>& rows, Pattern& out);

}  // namespace fill_patterns
