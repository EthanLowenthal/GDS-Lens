// Reads a layout without keeping its shapes as gdstk objects.
//
// gdstk's readers build a Library in which every polygon is a heap object of
// its own: a 96-byte Polygon struct (most of it an unused Repetition) and a
// separately allocated array of double-precision points, about 190 bytes for a
// rectangle. On a flat layout that is most of the parse's memory, and the
// flatten used to copy every polygon once more on top of it. The readers are
// still gdstk's, edited (see CMakeLists.txt) so that a polygon is handed to a
// ShapeSink as soon as it is read, which packs it into its cell's ShapeStore
// entry -- 8 bytes a point and 4 a polygon -- and reuses one scratch Polygon
// for the next.
//
// Everything else the readers produce is the Library it always was: cells,
// references, labels, paths and properties. So is any polygon that carries
// properties of its own, which stays a gdstk Polygon in its cell: the port
// metadata a layout library writes lives in polygon properties, and an OASIS
// reader holds pointers into a property list until the file ends. Code that
// needs a cell's polygons therefore reads two places: the cell's
// polygon_array, as before, and its ShapeStore entry.
//
// No GL, no DOM, no embind: the parse and the inspect index both read through
// here, and the tests drive it headlessly.
#ifndef GDS_LENS_LAYOUT_READER_HPP
#define GDS_LENS_LAYOUT_READER_HPP

#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <gdstk/gdstk.hpp>

namespace layout_reader {

// A run of polygons packed into two flat arrays: two 32-bit words per point
// and the index of each polygon's first point. A cell's own geometry is held
// as int32 database units (exact, as the file has it); the flatten turns the
// same words into float world coordinates, in place when it can, which is why
// they are untyped words rather than a vector of either. Fixed-size blocks
// rather than one growing array per layer: a vector that doubles needs its
// old and new storage at once and copies one into the other, and on a layer
// of tens of millions of shapes that is gigabytes at the moment the heap is
// fullest. Blocks are also small enough for the allocator to place them in
// the space freed by the blocks consumed before them.
struct PolyBlock {
    uint32_t* xy = nullptr;
    uint32_t xy_used = 0;  // words
    uint32_t xy_cap = 0;
    uint32_t* starts = nullptr;  // first point of each polygon
    uint32_t count = 0;          // polygons
    uint32_t count_cap = 0;

    PolyBlock() = default;
    PolyBlock(uint32_t words, uint32_t polygons);
    PolyBlock(const PolyBlock&) = delete;
    PolyBlock& operator=(const PolyBlock&) = delete;
    PolyBlock(PolyBlock&& other) noexcept { *this = std::move(other); }
    PolyBlock& operator=(PolyBlock&& other) noexcept;
    ~PolyBlock() { release(); }
    void release();

    uint32_t begin(uint32_t i) const { return starts[i]; }
    uint32_t end(uint32_t i) const { return i + 1 < count ? starts[i + 1] : xy_used / 2; }
    uint32_t points(uint32_t i) const { return end(i) - begin(i); }
};

inline int32_t word_int(uint32_t w) { return (int32_t)w; }
inline uint32_t int_word(int32_t v) { return (uint32_t)v; }
inline float word_float(uint32_t w) {
    float f;
    std::memcpy(&f, &w, sizeof f);
    return f;
}
inline uint32_t float_word(float f) {
    uint32_t w;
    std::memcpy(&w, &f, sizeof w);
    return w;
}

// Polygons appended block by block, in order.
struct BlockList {
    std::vector<PolyBlock> blocks;
    uint64_t polygons = 0;
    uint64_t points = 0;

    // Room for one polygon of n points; returns where its 2n words go.
    uint32_t* append(uint32_t n);
    // Moves a whole block onto the end of this list.
    void adopt(PolyBlock&& block);
    void clear();
};

// One layer of one cell's own polygons. A polygon with a repetition (OASIS
// writes arrays of vias as one shape with one) is stored once, like gdstk
// stores it, and listed in `reps` with where it is.
struct RepEntry {
    uint32_t block;
    uint32_t index;  // within the block
    gdstk::Repetition repetition;
};

struct LayerShapes {
    gdstk::Tag tag = 0;
    BlockList list;
    std::vector<RepEntry> reps;

    LayerShapes() = default;
    LayerShapes(const LayerShapes&) = delete;
    LayerShapes& operator=(const LayerShapes&) = delete;
    LayerShapes(LayerShapes&&) noexcept = default;
    LayerShapes& operator=(LayerShapes&&) noexcept = default;
    ~LayerShapes() { clear(); }
    void clear();
    // Polygons this layer draws: each repeated one counts once per copy.
    uint64_t expanded_polygons() const;
    uint64_t expanded_points() const;
};

struct CellShapes {
    std::vector<LayerShapes> layers;
    // Box of every stored polygon (its own points, not its repetition), in
    // database units. Valid when min_x <= max_x.
    int64_t min_x = INT64_MAX, min_y = INT64_MAX, max_x = INT64_MIN, max_y = INT64_MIN;
    uint64_t polygons = 0;  // as stored, repetitions not expanded

    LayerShapes& layer(gdstk::Tag tag);
    void clear() {
        layers.clear();
        polygons = 0;
    }
};

struct ShapeStore {
    // World units (µm) per stored integer unit: the file's database unit.
    double factor = 1.0;
    std::unordered_map<const gdstk::Cell*, CellShapes> cells;
    // Set when a coordinate did not fit an int32 and was clamped.
    bool clamped = false;

    CellShapes* find(const gdstk::Cell* cell) {
        auto it = cells.find(cell);
        return it == cells.end() ? nullptr : &it->second;
    }
    // A cell's own shapes, rounded back to database units.
    void add(const gdstk::Cell* cell, const gdstk::Polygon& polygon);
};

// What a reader calls in place of allocating a Polygon and appending it to
// its cell. begin() hands out the one scratch Polygon; the reader fills it as
// it would have filled its own, and then either flush() stores it, promote()
// keeps it as a real Polygon in the cell (it has properties), or discard()
// drops it (a split parse that is not reading its layer).
class ShapeSink {
   public:
    ShapeSink(ShapeStore& store, const gdstk::Set<gdstk::Tag>* shape_tags) : store_(store), tags_(shape_tags) {}
    ~ShapeSink();
    ShapeSink(const ShapeSink&) = delete;
    ShapeSink& operator=(const ShapeSink&) = delete;

    gdstk::Polygon* begin(gdstk::Cell* cell);
    bool pending() const { return pending_; }
    void flush();
    gdstk::Polygon* promote();
    void discard() { reset(); }
    void set_factor(double factor) { store_.factor = factor; }

   private:
    void reset();
    ShapeStore& store_;
    const gdstk::Set<gdstk::Tag>* tags_;
    gdstk::Polygon scratch_ = {};
    gdstk::Cell* cell_ = nullptr;
    bool pending_ = false;
    // Promoted polygons a split parse is not keeping (see promote).
    gdstk::Array<gdstk::Polygon*> orphans_ = {};
};

// The sink the readers send polygons to, set by read_layout for the length of
// one read. gdstk's readers are compiled from a copy of library.cpp that
// CMakeLists.txt edits to check this at each place they would allocate a
// Polygon; while it is null they do exactly what upstream's do.
extern ShapeSink* g_active_sink;

// Reads a GDSII or OASIS file, the format sniffed from its bytes, with its
// polygons sent to `store`. `shape_tags`, when given, keeps only shapes on
// those layers -- a split parse's share (see parseGdsToLayers) -- in the store
// and in the Library alike.
gdstk::Library read_layout(const char* path, double unit, double tolerance, int* format_out,
                           gdstk::ErrorCode* error_code, const gdstk::Set<gdstk::Tag>* shape_tags, ShapeStore& store);

}  // namespace layout_reader

#endif
