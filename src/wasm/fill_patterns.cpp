#include "fill_patterns.hpp"

#include <cmath>
#include <functional>

namespace fill_patterns {

namespace {

// Non-negative remainder, for the formulas below that subtract.
int wrap(int v, int m) { return ((v % m) + m) % m; }

Pattern make(int width, int height, const std::function<bool(int, int)>& drawn) {
    Pattern p;
    p.width = width;
    p.height = height;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) p.bits[y * kMaxSize + x] = drawn(x, y) ? 1 : 0;
    }
    return p;
}

// Diagonal lines one tile of `period` apart, `thickness` pixels wide. In the
// bitmap y runs down, so "\" (left-hatched) is x - y constant and "/"
// (right-hatched) is x + y constant. A period x period tile repeats exactly.
Pattern diagonal(int period, int thickness, bool left) {
    return make(period, period, [=](int x, int y) {
        return wrap(left ? x - y : x + y, period) < thickness;
    });
}

Pattern cross(int period, int thickness) {
    return make(period, period, [=](int x, int y) {
        return wrap(x - y, period) < thickness || wrap(x + y, period) < thickness;
    });
}

// Lines at a shallow angle (about 27 degrees: two pixels across for one
// down) or, transposed, a steep one (about 63 degrees). `down` lines fall to
// the right on screen.
bool shallow(int x, int y, int spacing, bool down) {
    int along = x / 2;
    return wrap(down ? y - along : y + along, spacing) == 0;
}

Pattern shallow_lines(int spacing, bool down) {
    return make(2 * spacing, spacing, [=](int x, int y) { return shallow(x, y, spacing, down); });
}

Pattern steep_lines(int spacing, bool down) {
    return make(spacing, 2 * spacing, [=](int x, int y) { return shallow(y, x, spacing, down); });
}

Pattern vertical(int period, int thickness) {
    return make(period, 1, [=](int x, int) { return x < thickness; });
}

Pattern horizontal(int period, int thickness) {
    return make(1, period, [=](int, int y) { return y < thickness; });
}

Pattern grid(int period, int thickness) {
    return make(period, period, [=](int x, int y) { return x < thickness || y < thickness; });
}

std::vector<Pattern> build_builtins() {
    std::vector<Pattern> v;
    // 0 solid, 1 hollow (nothing drawn).
    v.push_back(make(1, 1, [](int, int) { return true; }));
    v.push_back(make(1, 1, [](int, int) { return false; }));
    // 2 dotted, 3 coarsely dotted (staggered rows so the dots do not read
    // as a grid).
    v.push_back(make(2, 2, [](int x, int y) { return x == 0 && y == 0; }));
    v.push_back(make(8, 8, [](int x, int y) { return (x == 0 && y == 0) || (x == 4 && y == 4); }));
    // 4-7 left-hatched: plain, light, strong dense, strong sparse.
    v.push_back(diagonal(8, 1, true));
    v.push_back(diagonal(16, 1, true));
    v.push_back(diagonal(6, 2, true));
    v.push_back(diagonal(12, 2, true));
    // 8-11 the same, right-hatched.
    v.push_back(diagonal(8, 1, false));
    v.push_back(diagonal(16, 1, false));
    v.push_back(diagonal(6, 2, false));
    v.push_back(diagonal(12, 2, false));
    // 12 cross-hatched, 13 lightly cross-hatched.
    v.push_back(cross(8, 1));
    v.push_back(cross(16, 1));
    // 14 checkerboard of 2 px squares, 15 strong sparse cross-hatch,
    // 16 checkerboard of 4 px squares.
    v.push_back(make(4, 4, [](int x, int y) { return ((x / 2) + (y / 2)) % 2 == 0; }));
    v.push_back(cross(12, 2));
    v.push_back(make(8, 8, [](int x, int y) { return ((x / 4) + (y / 4)) % 2 == 0; }));
    // 17 rings, 18 discs, on an 8 px pitch.
    v.push_back(make(8, 8, [](int x, int y) {
        float d = std::hypot((float)x - 3.5f, (float)y - 3.5f);
        return d > 1.8f && d < 3.0f;
    }));
    v.push_back(make(8, 8, [](int x, int y) {
        return std::hypot((float)x - 3.5f, (float)y - 3.5f) < 2.6f;
    }));
    // 19 triangles pointing up, 20 pointing down.
    auto triangle = [](int x, int y) {
        // Rows 1..4 of an 8 x 8 cell are the sides of a ^, row 5 its base.
        if (y < 1 || y > 5) return false;
        if (y == 5) return true;
        return std::abs(x - 4) == y - 1;
    };
    v.push_back(make(8, 8, triangle));
    v.push_back(make(8, 8, [=](int x, int y) { return triangle(x, 7 - y); }));
    // 21 plus signs, 22 minus signs.
    v.push_back(make(8, 8, [](int x, int y) {
        return (x == 3 && y >= 1 && y <= 5) || (y == 3 && x >= 1 && x <= 5);
    }));
    v.push_back(make(8, 8, [](int x, int y) { return y == 3 && x >= 1 && x <= 5; }));
    // 23/24 shallow lines falling / rising to the right, 25/26 steep ones,
    // 27 the two shallow directions crossed.
    v.push_back(shallow_lines(8, true));
    v.push_back(shallow_lines(8, false));
    v.push_back(steep_lines(8, true));
    v.push_back(steep_lines(8, false));
    v.push_back(make(16, 8, [](int x, int y) { return shallow(x, y, 8, true) || shallow(x, y, 8, false); }));
    // 28 zig-zag, 29 wave.
    v.push_back(make(8, 8, [](int x, int y) { return y == std::abs(x - 4); }));
    v.push_back(make(16, 8, [](int x, int y) {
        constexpr float kTwoPi = 6.28318530718f;
        return y == (int)std::lround(2.0f + 2.0f * std::sin(kTwoPi * (float)x / 16.0f));
    }));
    // 30 dense dither (three pixels in four), 31 light dither (one in
    // sixteen).
    v.push_back(make(2, 2, [](int x, int y) { return !(x == 1 && y == 1); }));
    v.push_back(make(4, 4, [](int x, int y) { return x == 0 && y == 0; }));
    // 32-36 vertical lines: dense, plain, thick, sparse, sparse thick.
    v.push_back(vertical(2, 1));
    v.push_back(vertical(4, 1));
    v.push_back(vertical(4, 2));
    v.push_back(vertical(8, 1));
    v.push_back(vertical(8, 2));
    // 37-41 the same, horizontal.
    v.push_back(horizontal(2, 1));
    v.push_back(horizontal(4, 1));
    v.push_back(horizontal(4, 2));
    v.push_back(horizontal(8, 1));
    v.push_back(horizontal(8, 2));
    // 42-46 grids: dense, plain, thick, sparse, sparse thick.
    v.push_back(grid(4, 1));
    v.push_back(grid(8, 1));
    v.push_back(grid(8, 2));
    v.push_back(grid(16, 1));
    v.push_back(grid(16, 2));
    return v;
}

// Light patterns first: a layout opens with several layers stacked, and the
// lighter the fill the more of what is underneath shows through it.
constexpr int kAutoCycle[] = {
    5,   // light "\" hatch
    9,   // light "/" hatch
    3,   // sparse dots
    13,  // light cross-hatch
    24,  // shallow rising lines
    25,  // steep falling lines
    4,   // "\" hatch
    8,   // "/" hatch
    45,  // sparse grid
    23,  // shallow falling lines
    26,  // steep rising lines
    17,  // rings
};

}  // namespace

const std::vector<Pattern>& builtins() {
    static const std::vector<Pattern> patterns = build_builtins();
    return patterns;
}

int builtin_count() { return (int)builtins().size(); }

int auto_pattern(uint32_t seed) {
    constexpr uint32_t n = sizeof(kAutoCycle) / sizeof(kAutoCycle[0]);
    return kAutoCycle[seed % n];
}

bool parse_pattern_rows(const std::vector<std::string>& rows, Pattern& out) {
    if (rows.empty() || (int)rows.size() > kMaxSize) return false;
    const size_t width = rows[0].size();
    if (width == 0 || (int)width > kMaxSize) return false;
    Pattern p;
    p.width = (int)width;
    p.height = (int)rows.size();
    for (size_t y = 0; y < rows.size(); y++) {
        if (rows[y].size() != width) return false;
        for (size_t x = 0; x < width; x++) {
            char c = rows[y][x];
            p.bits[y * kMaxSize + x] = (c == '*' || c == '1') ? 1 : 0;
        }
    }
    out = p;
    return true;
}

}  // namespace fill_patterns
