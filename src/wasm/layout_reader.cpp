// See layout_reader.hpp. The readers themselves are gdstk's, compiled from the
// copy of library.cpp that CMakeLists.txt edits to call the sink below.
#include "layout_reader.hpp"

#include "gds_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace layout_reader {

using namespace gdstk;

namespace {

// 64 KB of points per block, and room for a polygon per two points.
constexpr uint32_t kBlockWords = 16384;
constexpr uint32_t kBlockPolygons = kBlockWords / 4;

}  // namespace

PolyBlock::PolyBlock(uint32_t words, uint32_t polygons) {
    xy = (uint32_t*)std::malloc((size_t)words * sizeof(uint32_t));
    starts = (uint32_t*)std::malloc((size_t)polygons * sizeof(uint32_t));
    if (!xy || !starts) {
        // The heap is full. Nothing downstream can do anything useful with a
        // partial layout, and the module turns an abort into an explanation.
        std::abort();
    }
    xy_cap = words;
    count_cap = polygons;
}

PolyBlock& PolyBlock::operator=(PolyBlock&& other) noexcept {
    if (this != &other) {
        release();
        xy = other.xy;
        xy_used = other.xy_used;
        xy_cap = other.xy_cap;
        starts = other.starts;
        count = other.count;
        count_cap = other.count_cap;
        other.xy = nullptr;
        other.starts = nullptr;
        other.xy_used = other.xy_cap = other.count = other.count_cap = 0;
    }
    return *this;
}

void PolyBlock::release() {
    std::free(xy);
    std::free(starts);
    xy = nullptr;
    starts = nullptr;
    xy_used = xy_cap = count = count_cap = 0;
}

uint32_t* BlockList::append(uint32_t n) {
    const uint32_t words = 2 * n;
    if (blocks.empty() || blocks.back().xy_cap - blocks.back().xy_used < words ||
        blocks.back().count == blocks.back().count_cap) {
        // A polygon bigger than a block gets a block of its own size.
        blocks.emplace_back(std::max(kBlockWords, words), kBlockPolygons);
    }
    PolyBlock& b = blocks.back();
    b.starts[b.count++] = b.xy_used / 2;
    uint32_t* out = b.xy + b.xy_used;
    b.xy_used += words;
    polygons++;
    points += n;
    return out;
}

void BlockList::adopt(PolyBlock&& block) {
    polygons += block.count;
    points += block.xy_used / 2;
    blocks.push_back(std::move(block));
}

void BlockList::clear() {
    std::vector<PolyBlock>().swap(blocks);
    polygons = 0;
    points = 0;
}

void LayerShapes::clear() {
    for (RepEntry& r : reps) r.repetition.clear();
    std::vector<RepEntry>().swap(reps);
    list.clear();
}

uint64_t LayerShapes::expanded_polygons() const {
    uint64_t total = list.polygons;
    for (const RepEntry& r : reps) {
        const uint64_t copies = r.repetition.get_count();
        if (copies > 1) total += copies - 1;
    }
    return total;
}

uint64_t LayerShapes::expanded_points() const {
    uint64_t total = list.points;
    for (const RepEntry& r : reps) {
        const uint64_t copies = r.repetition.get_count();
        if (copies > 1) total += (copies - 1) * list.blocks[r.block].points(r.index);
    }
    return total;
}

LayerShapes& CellShapes::layer(Tag tag) {
    // Cells hold a handful of layers, and consecutive shapes are usually on
    // the same one, so the last match is checked first.
    if (!layers.empty() && layers.back().tag == tag) return layers.back();
    for (LayerShapes& l : layers) {
        if (l.tag == tag) return l;
    }
    layers.emplace_back();
    layers.back().tag = tag;
    return layers.back();
}

void ShapeStore::add(const Cell* cell, const Polygon& polygon) {
    const uint64_t n = polygon.point_array.count;
    if (n == 0 || n > UINT32_MAX / 2) return;
    CellShapes& shapes = cells[cell];
    LayerShapes& layer = shapes.layer(polygon.tag);
    uint32_t* out = layer.list.append((uint32_t)n);
    const double inv = factor > 0.0 ? 1.0 / factor : 1.0;
    for (uint64_t i = 0; i < n; i++) {
        const Vec2& p = polygon.point_array[i];
        int64_t ix = std::llround(p.x * inv);
        int64_t iy = std::llround(p.y * inv);
        if (ix > INT32_MAX || ix < INT32_MIN || iy > INT32_MAX || iy < INT32_MIN) {
            clamped = true;
            ix = std::clamp<int64_t>(ix, INT32_MIN, INT32_MAX);
            iy = std::clamp<int64_t>(iy, INT32_MIN, INT32_MAX);
        }
        out[2 * i] = int_word((int32_t)ix);
        out[2 * i + 1] = int_word((int32_t)iy);
        shapes.min_x = std::min(shapes.min_x, ix);
        shapes.max_x = std::max(shapes.max_x, ix);
        shapes.min_y = std::min(shapes.min_y, iy);
        shapes.max_y = std::max(shapes.max_y, iy);
    }
    shapes.polygons++;
    if (polygon.repetition.type != RepetitionType::None && polygon.repetition.get_count() > 1) {
        RepEntry entry{(uint32_t)(layer.list.blocks.size() - 1), layer.list.blocks.back().count - 1, {}};
        entry.repetition.copy_from(polygon.repetition);
        layer.reps.push_back(entry);
    }
}

Polygon* ShapeSink::begin(Cell* cell) {
    if (pending_) flush();
    reset();
    cell_ = cell;
    pending_ = true;
    return &scratch_;
}

void ShapeSink::reset() {
    scratch_.clear();
    scratch_ = Polygon{};
    cell_ = nullptr;
    pending_ = false;
}

void ShapeSink::flush() {
    if (!pending_) return;
    if (cell_ && (!tags_ || tags_->has_value(scratch_.tag))) store_.add(cell_, scratch_);
    reset();
}

Polygon* ShapeSink::promote() {
    Polygon* polygon = (Polygon*)allocate_clear(sizeof(Polygon));
    *polygon = scratch_;
    scratch_ = Polygon{};
    const bool keep = cell_ && (!tags_ || tags_->has_value(polygon->tag));
    if (keep) cell_->polygon_array.append(polygon);
    cell_ = nullptr;
    pending_ = false;
    if (!keep) {
        // Still handed back: the caller attaches properties to it. Parked on
        // a list freed with the sink rather than leaked.
        orphans_.append(polygon);
    }
    return polygon;
}

ShapeSink::~ShapeSink() {
    reset();
    for (uint64_t i = 0; i < orphans_.count; i++) {
        orphans_[i]->clear();
        free_allocation(orphans_[i]);
    }
    orphans_.clear();
}

ShapeSink* g_active_sink = nullptr;

Library read_layout(const char* path, double unit, double tolerance, int* format_out, ErrorCode* error_code,
                    const Set<Tag>* shape_tags, ShapeStore& store) {
    const gds_common::FileFormat format = gds_common::detect_format(path);
    if (format_out) *format_out = (int)format;
    ShapeSink sink(store, shape_tags);
    g_active_sink = &sink;
    Library lib = format == gds_common::FileFormat::Oasis
                      ? gdstk::read_oas(path, unit, tolerance, error_code)
                      : gdstk::read_gds(path, unit, tolerance, shape_tags, error_code);
    g_active_sink = nullptr;
    // The last shape, which no later record came along to store. A reader
    // that failed has freed the cells, so its shape goes with them.
    if (error_code && gds_common::is_fatal(*error_code)) {
        sink.discard();
    } else {
        sink.flush();
    }
    // The OASIS reader has no layer filter of its own; the store's shapes
    // were filtered as they were read, and this filters what the Library
    // kept (shapes with properties, and paths).
    if (format == gds_common::FileFormat::Oasis && shape_tags) gds_common::filter_shape_tags(lib, *shape_tags);
    return lib;
}

}  // namespace layout_reader
