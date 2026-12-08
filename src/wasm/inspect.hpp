// Click-to-inspect: which shapes and text labels lie under a point, and where
// each one came from in the cell hierarchy.
//
// The renderer cannot answer that from what it keeps. Its static geometry is
// flattened into one world-space buffer per layer with no record of which cell
// or placement put a polygon there, and after uploadLayers only the GPU copy
// survives. So this works from the layout itself instead: the file is read
// again (in a Worker of its own, see wasm-worker.js) and kept *unflattened*,
// as one compact geometry list per cell plus that cell's placements. A query
// walks down from the drawn top cells, carrying the point into each placed
// cell's own frame, so the cell path and the specific placement fall out of
// the walk rather than having to be stored per polygon.
//
// What that costs is the hierarchy's own size rather than the flattened one:
// 8 bytes per vertex of each cell's own geometry (int32 database units), 8
// bytes per polygon, and 48 bytes per placement record, where an array
// reference is one record however many copies it makes. A text label costs
// 32 bytes plus its text. Each cell's spatial grid is built on its first
// query, about 4 to 8 bytes per item. A cell placed a million times costs its
// geometry once, which is the case flattening is worst at. Every cell's
// vertices, polygons, placements and labels sit in one shared array each, so
// the whole index moves between Workers as a few buffers (see Snapshot).
//
// Labels are drawn upright at a fixed size on screen (see stroke_font.hpp),
// whatever the placements above them do, so a label is hit where its drawn
// text box is at the zoom the query names, not at any size in the layout.
//
// No GL, no DOM and no embind here: renderer.cpp wraps this for the module's
// exports, and the tests drive it headlessly in Node.
#ifndef GDS_LENS_INSPECT_HPP
#define GDS_LENS_INSPECT_HPP

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <gdstk/gdstk.hpp>

#include "layout_reader.hpp"
#include "property_json.hpp"

namespace inspect {

// A 2x3 affine, column vector convention: (a b; c d) then (tx, ty).
struct Xform {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, tx = 0.0, ty = 0.0;

    gdstk::Vec2 apply(double x, double y) const { return {a * x + b * y + tx, c * x + d * y + ty}; }
    double det() const { return a * d - b * c; }
};

// One step of the path from a drawn top cell down to the cell that owns a
// shape. The first step is the top cell itself and carries no placement.
struct PathStep {
    std::string cell;
    // Which of the parent's placements of this cell the walk went through:
    // `sibling` of `siblings` references in the parent that place this same
    // cell (0-based), and for a repeated (array) reference, the copy within
    // it. column/row are set for a rectangular or regular array, `copy` for
    // every repeated reference. -1 where not applicable.
    int64_t sibling = -1;
    int64_t siblings = 0;
    int64_t copy = -1;
    int64_t copies = 0;
    int64_t column = -1;
    int64_t row = -1;
    // Property lists (ids into the index's table, 0 for none): the cell's own,
    // and the reference's that placed it. The top step has no reference.
    uint32_t cell_properties = 0;
    uint32_t reference_properties = 0;
    // The box this step's whole subtree covers, in world µm: min x, min y,
    // max x, max y. For a placement, the box of that one placement (that one
    // copy of an array); for the top step, the top cell's. What a pick at
    // this level selects and outlines. All zero for an empty cell.
    double box[4] = {0.0, 0.0, 0.0, 0.0};
};

struct Hit {
    gdstk::Tag tag = 0;
    // A text label rather than a polygon. Then `points` is its anchor alone,
    // `area` is 0, and the label fields below are set.
    bool label = false;
    std::vector<PathStep> path;
    // The owning cell's frame mapped into world space: what the walk
    // composed on its way down.
    Xform placement;
    // The polygon in world space, x/y interleaved.
    std::vector<double> points;
    // Area in µm² (the absolute shoelace area, in world units).
    double area = 0.0;
    // Distance in µm from the queried point to the nearest point on the
    // polygon's outline, 0 when the point is on an edge.
    double edge_distance = 0.0;
    // Where the layer sits in the draw order the caller passed (higher is
    // drawn later, so on top); -1 when it passed none for this tag.
    double rank = -1.0;

    // For a label: its text, the gdstk Anchor it is drawn from, and the box
    // it is drawn in as pixel offsets from the anchor (stroke_font's
    // text_box_px). `edge_distance` is then the distance to that box at the
    // queried zoom, 0 inside it. The rotation (degrees counterclockwise) and
    // magnification are the label's own composed with the placements above
    // it; the label is drawn upright and unscaled whatever they are.
    std::string text;
    uint8_t anchor = 5;
    float box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    double rotation = 0.0;
    double magnification = 1.0;

    // The shape's or label's property list (an id into the index's table, 0
    // for none). A path's outline carries the path's.
    uint32_t properties = 0;
};

// One reference, without the per-copy expansion an array would need.
struct Placement {
    double tx, ty;
    double rotation;
    double magnification;
    uint32_t child;
    // Which of the parent's references to `child` this is (0-based).
    uint32_t sibling;
    // Index into the parent's repetitions, or kNoRep.
    uint32_t rep;
    uint32_t x_reflection;
};
static_assert(sizeof(Placement) == 48, "Placement crosses between Workers as raw bytes");

// One text label in its cell's frame. Its text is `length` bytes at `text` in
// the index's shared text.
struct LabelRecord {
    int32_t x, y;
    uint32_t text;
    uint32_t length;
    uint32_t tag;
    float rotation;
    float magnification;
    uint8_t anchor;
    uint8_t unused[3];
};
static_assert(sizeof(LabelRecord) == 32, "LabelRecord crosses between Workers as raw bytes");

constexpr uint32_t kNoRep = 0xFFFFFFFFu;

// A built index as a handful of flat arrays, which is how it moves from the
// Worker that read the file to the one that answers queries (see
// inspectLoad in renderer.cpp for why there are two). The shared arrays are
// moved out whole; `counts` says how much of each is each node's.
struct Snapshot {
    double grid = 0.001;
    std::string root;
    std::vector<std::string> names;
    std::vector<uint32_t> roots;
    // Per node: vertices, polygons, placements, repetitions, labels.
    std::vector<double> counts;
    std::vector<int32_t> xy;
    std::vector<uint32_t> starts;
    std::vector<uint32_t> tag_index;
    std::vector<double> tags;
    std::vector<Placement> placements;
    std::vector<LabelRecord> labels;
    std::string text;
    // Per repetition: type, columns, rows, v1.x, v1.y, v2.x, v2.y (spacing in
    // v1 for a rectangular one), n, then n listed offsets (pairs for Explicit,
    // single coordinates for ExplicitX/Y).
    std::vector<double> reps;
    // 10 per node: own box, subtree box, then own and subtree label reach.
    std::vector<double> boxes;
    // Property lists. Each node's own list id, then (index, id) pairs for the
    // polygons, labels and placements that carry one, by their position in
    // the shared arrays. Most files have none, so the pairs cost nothing
    // there. `property_lists` is the table the ids point into, as JSON (see
    // property_json.hpp); only the viewer reads it.
    std::vector<uint32_t> node_properties;
    std::vector<uint32_t> polygon_properties;
    std::vector<uint32_t> label_properties;
    std::vector<uint32_t> placement_properties;
    std::string property_lists;
};

struct QueryResult {
    std::vector<Hit> hits;
    // Every hit found before the limit was applied.
    uint64_t total = 0;
    // The walk stopped early on its placement budget (see kMaxVisits).
    bool truncated = false;
};

class Index {
   public:
    Index() = default;
    ~Index();
    Index(const Index&) = delete;
    Index& operator=(const Index&) = delete;

    // Converts every cell reachable from the drawn top cells (all of them, or
    // only `root_name` when it names a cell) and frees the library's geometry
    // as it goes. The caller still owns `lib` and frees what is left of it.
    // `shapes`, when given, holds the polygons the reader kept out of `lib`
    // (see layout_reader.hpp); each cell's are consumed as it is converted.
    void build(gdstk::Library& lib, const std::string& root_name, layout_reader::ShapeStore* shapes = nullptr);

    // The shapes on the given layers within `tolerance` of (x, y), all in world
    // µm. `ranks` maps each tag to its position in the draw order; shapes on a
    // tag absent from it are skipped, which is how hidden layers are left out.
    // With `label_px` (world µm per screen pixel) above 0, labels are found
    // too: those whose drawn text box at that zoom is within `tolerance` of
    // the point. Sorted nearest edge first (see the definition), and at most
    // `limit` are returned with their geometry.
    QueryResult query(double x, double y, double tolerance, const std::unordered_map<gdstk::Tag, double>& ranks,
                      size_t limit, double label_px = 0.0);

    // Moves the index out into a Snapshot, leaving this one empty.
    Snapshot take();
    // Rebuilds an index from what take() produced.
    void restore(Snapshot&& snapshot);

    // The file's database unit, in µm: the step every coordinate sits on.
    double grid() const { return grid_; }
    // The cell drawn as the top, or empty when every top cell is.
    const std::string& root() const { return root_; }
    uint64_t vertex_count() const;
    uint64_t polygon_count() const;
    uint64_t placement_count() const;
    uint64_t label_count() const;

   private:
    struct Box {
        double min_x = HUGE_VAL, min_y = HUGE_VAL, max_x = -HUGE_VAL, max_y = -HUGE_VAL;
        bool valid() const { return min_x <= max_x; }
        void add(double x, double y) {
            if (x < min_x) min_x = x;
            if (x > max_x) max_x = x;
            if (y < min_y) min_y = y;
            if (y > max_y) max_y = y;
        }
        void add(const Box& b) {
            if (!b.valid()) return;
            add(b.min_x, b.min_y);
            add(b.max_x, b.max_y);
        }
        bool contains(double x, double y, double pad) const {
            return x >= min_x - pad && x <= max_x + pad && y >= min_y - pad && y <= max_y + pad;
        }
    };

    // Uniform grid over a cell's items in its own frame: polygons are items
    // [0, polygon count), placements follow, then labels (by their anchors).
    // Items too big for a few bins sit
    // in `big` and are checked on every query.
    struct Grid {
        double x0 = 0.0, y0 = 0.0, bin_w = 1.0, bin_h = 1.0;
        int nx = 0, ny = 0;
        std::vector<uint32_t> bin_start;
        std::vector<uint32_t> items;
        std::vector<uint32_t> big;
    };

    // A cell: its runs in the shared arrays, and what is its alone.
    struct Node {
        std::string name;
        // Its vertices are xy_[2*xy_begin ...], `vertices` of them.
        size_t xy_begin = 0, vertices = 0;
        // Its polygons are starts_/tag_index_[poly_begin ...]; polygon i's
        // first vertex is xy_begin + starts_[poly_begin + i].
        size_t poly_begin = 0, polygons = 0;
        size_t place_begin = 0, placements = 0;
        size_t label_begin = 0, labels = 0;
        // How far, in screen pixels, the drawn text box of any of its own
        // labels reaches from the label's anchor, and the same over the cells
        // it places; 0 with none. A query widens its search by this much at
        // its zoom, since a label drawn from an anchor outside the cell's box
        // can still cover the point.
        float reach = 0.0f;
        float subtree_reach = 0.0f;
        std::vector<gdstk::Repetition> reps;
        // How many of this cell's references place each child.
        std::unordered_map<uint32_t, uint32_t> sibling_counts;
        uint32_t properties = 0;
        Box own;
        Box subtree;
        bool grid_built = false;
        Grid grid;
    };

    struct Walk {
        double x, y, tolerance;
        // World µm per screen pixel, 0 when labels are not wanted, and the
        // tolerance in pixels.
        double label_px = 0.0, tolerance_px = 0.0;
        const std::unordered_map<gdstk::Tag, double>* ranks;
        std::vector<PathStep> path;
        std::vector<Hit> hits;
        uint64_t visits = 0;
        bool truncated = false;
    };

    uint32_t node_for(gdstk::Cell* cell, std::vector<gdstk::Cell*>& pending);
    void convert(gdstk::Cell* cell, uint32_t index, std::vector<gdstk::Cell*>& pending);
    void append_polygon(Node& node, const gdstk::Polygon* poly, double dx, double dy, uint32_t properties);
    // A stored polygon: n points as int32 database units, moved by (dx, dy)
    // of the same.
    void append_stored(Node& node, const uint32_t* words, uint32_t n, int64_t dx, int64_t dy, gdstk::Tag tag);
    layout_reader::ShapeStore* shapes_ = nullptr;
    void append_label(Node& node, const gdstk::Label* label, double dx, double dy, uint32_t properties);
    // The id stored for item `index` in one of the (index, id) pair lists.
    static uint32_t find_properties(const std::vector<uint32_t>& pairs, size_t index);
    // Polygon i of a node, as a range of vertex indices into xy_.
    size_t poly_first(const Node& node, size_t i) const { return node.xy_begin + starts_[node.poly_begin + i]; }
    size_t poly_end(const Node& node, size_t i) const {
        return i + 1 < node.polygons ? poly_first(node, i + 1) : node.xy_begin + node.vertices;
    }
    uint32_t tag_slot(gdstk::Tag tag);
    const Box& subtree_box(uint32_t index, std::vector<uint8_t>& state);
    Box placement_box(const Node& parent, const Placement& p) const;
    void build_grid(Node& node);
    void visit(uint32_t index, const Xform& to_world, Walk& walk);
    void visit_placement(Node& node, const Placement& p, const Xform& to_world, double lx, double ly,
                         double ltol, double scale, Walk& walk);
    // How far around a point (x, y in its frame) a node's subtree has to be
    // searched, in that frame: the tolerance, or its labels' reach.
    double reach_of(const Node& node, double ltol, double scale, const Walk& walk) const;
    void label_hit(const Node& node, uint32_t i, const Xform& to_world, Walk& walk) const;
    static void world_box(const Box& b, const Xform& to_world, double out[4]);
    void descend(Node& parent, const Placement& p, const Xform& to_world, double ox, double oy, int64_t copy,
                 int64_t copies, int64_t column, int64_t row, Walk& walk);
    bool polygon_hit(const Node& node, uint32_t i, double x, double y, double tol) const;

    std::vector<Node> nodes_;
    std::vector<int32_t> xy_;
    std::vector<uint32_t> starts_;
    std::vector<uint32_t> tag_index_;
    std::vector<Placement> placements_;
    std::vector<LabelRecord> labels_;
    std::string text_;
    std::vector<uint32_t> roots_;
    std::unordered_map<gdstk::Cell*, uint32_t> index_of_;
    std::vector<gdstk::Tag> tags_;
    std::unordered_map<gdstk::Tag, uint32_t> tag_slots_;
    double grid_ = 0.001;
    std::string root_;
    property_json::Table property_table_;
    std::vector<uint32_t> polygon_properties_;
    std::vector<uint32_t> label_properties_;
    std::vector<uint32_t> placement_properties_;
};

}  // namespace inspect

#endif  // GDS_LENS_INSPECT_HPP
