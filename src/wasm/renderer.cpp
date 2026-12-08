// Owns everything viewer.js's WebGL2 code used to do: GL context + shader
// setup, layer-batched vertex buffers, camera (pan/zoom) state, input
// handling, .lyp color parsing, and scale-bar text/width. JS never touches
// per-polygon data directly.
//
// parseGdsToLayers() (parse + flatten + triangulate, no GL/DOM) runs inside
// a Worker instantiated from this same module (see wasm-worker.js) so large
// files don't block the main thread; its result crosses back over
// postMessage and uploadLayers() (GL upload only) applies it on the main
// thread, which owns the canvas.
//
// GDS bytes arrive via MEMFS: gdstk's read_gds()/read_oas() take a filename
// and do FILE* I/O internally, so staging the bytes there is the simplest way
// to hand them something that started as a postMessage payload.
//
// Three self-contained pieces sit in their own files, since none of them
// touch any of the renderer state below: the GLSL sources (shaders.hpp), the
// stroke font the labels are drawn with (stroke_font.hpp), and the string and
// color primitives the .lyp reader is built on (lyp_util.hpp).

#include <GLES3/gl3.h>

#include <emscripten/bind.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/val.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <gdstk/gdstk.hpp>

// earcut reads a point's coordinates through this trait, so gdstk's Vec2 can be
// fed to it directly with no copy or adapter type. Both the header and gdstk
// have to be included first: the primary template is declared in one and the
// type being specialized on comes from the other.
#include <mapbox/earcut.hpp>

namespace mapbox {
namespace util {
template <>
struct nth<0, gdstk::Vec2> {
    inline static double get(const gdstk::Vec2& p) { return p.x; }
};
template <>
struct nth<1, gdstk::Vec2> {
    inline static double get(const gdstk::Vec2& p) { return p.y; }
};
}  // namespace util
}  // namespace mapbox

#include "gds_common.hpp"
#include "inspect.hpp"
#include "property_json.hpp"
#include "kfactory_ports.hpp"
#include "layout_reader.hpp"
#include "fill_patterns.hpp"
#include "netlist.hpp"
#include "lyp_util.hpp"
#include "shaders.hpp"
#include "stroke_font.hpp"

using namespace emscripten;

// Emscripten resolves an event/context target string by consulting
// specialHTMLTargets first and only then document.querySelector (see
// findEventTarget in its libhtml5.js). A canvas inside a shadow root is not
// reachable by selector, so JS registers the element under this name and the
// lookup finds it there. Nothing changes for a plain page: the same
// registration is done either way.
static const char* kCanvasTarget = "!gdsLensCanvas";

// The node this renderer looks its elements up in. `document` by default, so
// a plain page behaves exactly as before; a host that mounts the viewer in a
// shadow root calls setRoot() with it instead, because document.getElementById
// does not cross a shadow boundary. ShadowRoot is a DocumentFragment, which
// implements NonElementParentNode, so getElementById works on both and every
// call site below is unchanged apart from what it asks.
val dom_root() {
    // Read off the module object rather than held in a C++ global, so it is
    // already in place before main() runs: the host passes it in the very
    // object it instantiates the module with, and there is no window in which
    // this could fall back to `document` by accident.
    val root = val::module_property("gdsLensRoot");
    if (root.isUndefined() || root.isNull()) return val::global("document");
    return root;
}
using namespace gdstk;

namespace {

// One reused cell's geometry, uploaded once and drawn instance_count times
// via glDraw*Instanced with a per-instance 2x3 affine (see a_iCol0/a_iCol1/
// a_iTranslate in kVertexShaderSrc) -- built from an instance group produced
// by collect_instanced() so that a cell placed 100,000 times (whether as one
// AREF or 100,000 individual SREFs at different positions/rotations) costs
// one unique shape's worth of triangulation/VBO memory instead of 100,000
// copies of it. outline_vbo (every point), outline_ebo and fill_ebo hold the *unit* shape (the
// cell's geometry in its own local frame); instance_vbo holds 6 floats
// (col0.xy, col1.xy, translate.xy) per instance, bound with
// glVertexAttribDivisor so it advances once per instance.
struct InstancedBatch {
    // The attribute setup for the two draws below, baked once at upload time
    // (see make_vao): the unit shape's position attribute plus the three
    // per-instance affine attributes and their divisors, which are the same
    // every frame and used to be re-issued every frame. Binding one of these
    // is ~20 WebGL calls that are no longer made per batch per frame, and a
    // real chip has tens of thousands of batches.
    GLuint fill_vao = 0;
    GLuint outline_vao = 0;
    // Triangles as indices into outline_vbo, which holds the fill's points
    // too (see build_layer_entry).
    GLuint fill_ebo = 0;
    GLsizei fill_index_count = 0;
    GLuint outline_vbo = 0;
    GLuint outline_ebo = 0;
    GLsizei outline_index_count = 0;
    // Vertices in outline_vbo, as opposed to indices into it -- what the pick
    // pass draws as GL_POINTS to find a vertex to snap the ruler to.
    GLsizei outline_vertex_count = 0;
    // Shared across every layer touched by the same instance group (a group
    // can span multiple layers, e.g. metal + via) -- deleting the same GL
    // buffer name more than once is a defined no-op per the GL/WebGL2 spec,
    // so clear_layers() doesn't need to track ownership per copy.
    GLuint instance_vbo = 0;
    GLsizei instance_count = 0;
    // The whole group's unit shape's box in its own frame (min x, min y,
    // max x, max y), over every layer it touches: what decides when a copy is
    // small enough to be drawn as a box instead (see SmallInstanceGroup).
    float unit_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    // The smallest and largest copy's size in world µm (the larger of its
    // width and height): with the zoom, says whether every copy, none or
    // some are under kSmallInstancePx, so the draw can skip the geometry or
    // the boxes outright rather than test every vertex.
    // Both unbounded until measured, which draws every copy as itself.
    float extent_min = HUGE_VALF;
    float extent_max = HUGE_VALF;
};

constexpr GLsizei kInstanceStrideFloats = 6;  // col0.xy, col1.xy, translate.xy

// A placed copy of a repeated (instanced) cell drawn smaller than this, in
// CSS pixels, in both directions is drawn as one filled box in a color of
// the cell's instead of its own geometry: at that size the geometry is a few
// pixels of noise that still costs its full triangle count, and an empty
// spot would hide that something is there at all.
constexpr float kSmallInstancePx = 3.0f;

// One instance group as the small-copy boxes draw it: a VAO pairing the
// shared unit square with the group's per-instance affines, the unit shape's
// box, its world box for culling, and the layers it touches, most vertices
// first. A box takes the color of the first of those layers that is shown,
// so hiding the main layer moves the boxes to the next one rather than
// losing them.
struct SmallInstanceGroup {
    GLuint vao = 0;
    GLsizei instance_count = 0;
    int slot = 0;
    float unit_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float world_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float extent_min = 0.0f;
    std::vector<uint64_t> tags;
};

// One pair of VBOs per layer (fill triangles + outline points) holding all
// of that layer's non-instanced polygons back-to-back, plus per-polygon
// (first, count) ranges so each polygon's boundary can be expanded into its
// own closed ring of GL_LINES edges (a shared vertex buffer alone doesn't say
// where one polygon's boundary ends and the next begins), and triangle fans
// from ear-clipping are similarly per-polygon. Repeated references on this
// layer are drawn separately via instanced_batches instead of being flattened
// in here.
// One flattened GDSII/OASIS label: its world-space origin (the reference tree
// is already applied -- see collect_instanced), the text itself, and the
// anchor telling which corner/edge of the text box that origin is. Kept
// CPU-side rather than baked into a VBO at load time because the glyphs are
// drawn at a fixed pixel size for only the labels currently on screen, which
// is a per-view decision (see rebuild_text_buffer) -- and because a full chip's
// worth of labels turned into geometry up front is hundreds of MB of vertices
// for text that is unreadable mush at anything but a close zoom.
struct TextLabel {
    float x = 0.0f, y = 0.0f;
    // gdstk's Anchor enum value (NW=0, N=1, NE=2, W=4, O=5, E=6, SW=8, S=9,
    // SE=10): bits 2-3 select the vertical edge, bits 0-1 the horizontal one.
    uint8_t anchor = 5;  // Anchor::O (centered), gdstk's default
    std::string text;
};

struct LayerBuffer {
    // Which comparison slot this entry's geometry came from: 0 for the only
    // layout a single-file viewer ever holds, 1 for the second one a
    // comparison view loads alongside it. The (layer, datatype) pair is NOT
    // unique across slots -- 10/0 from each of two layouts is two entries,
    // which is the whole point: they are drawn, blended and differenced
    // against each other rather than merged into one table.
    int source = 0;
    uint32_t layer;
    // GDS datatype: layers are keyed on the (layer, datatype) pair, not the
    // layer number alone, since real PDKs put many distinct styles on the same
    // layer number distinguished only by datatype. tag() packs the pair into
    // gdstk's 64-bit Tag, the key used by g_lyp_info and every by-tag bucket.
    uint32_t datatype = 0;
    uint64_t tag() const { return make_tag(layer, datatype); }
    // As InstancedBatch's, minus the per-instance attributes: this geometry
    // is drawn once, not per placement.
    GLuint fill_vao = 0;
    GLuint outline_vao = 0;
    GLuint outline_vbo = 0;
    // Triangles as indices into outline_vbo (see InstancedBatch).
    GLuint fill_ebo = 0;
    // Index buffer over outline_vbo, holding every polygon's boundary as
    // explicit GL_LINES edge pairs (see upload_geometry) -- lets draw_frame
    // draw every outline polygon on the layer in a single glDrawElements call
    // when the whole layer is on screen, instead of one glDrawArrays per
    // polygon.
    GLuint outline_ebo = 0;
    GLsizei outline_index_count = 0;
    // Vertices in outline_vbo, as opposed to indices into it (outline_ebo names
    // each one twice, once per edge it belongs to) -- what the pick pass draws
    // as GL_POINTS to find a vertex to snap the ruler to.
    GLsizei outline_vertex_count = 0;
    // Indices in fill_ebo: the whole layer's fill is one glDrawElements.
    GLsizei fill_index_count = 0;
    // Repeated references on this layer -- see InstancedBatch.
    std::vector<InstancedBatch> instanced_batches;
    // This layer's labels, in world space (see TextLabel). Drawn only while
    // the Text toggle is on, and folded into the cull box below so a
    // text-only layer (labels but no polygons at all, which real decks do
    // have) still passes draw_frame's bbox test.
    std::vector<TextLabel> labels;
    // Logical polygon count on this layer, including instanced copies
    // (unit-shape polygon count * instance_count for each batch) -- every
    // layer draws unconditionally in one call each for fill/outline (see
    // draw_frame), so per-polygon geometry doesn't need to stick around at
    // runtime, just this count for the UI/stats readout.
    uint32_t polygon_count = 0;
    std::array<float, 4> fill_color{};
    std::array<float, 4> frame_color{};
    // The fill pattern: an index into g_patterns (= a layer of the pattern
    // texture array), its .lyp name ("I5", "C0") for the layer list, and how
    // many rows it is shifted down (see kFragmentShaderSrc).
    int pattern = 0;
    std::string pattern_name;
    int pattern_shift = 0;
    bool visible = true;
    // Union of every polygon's bbox on this layer, so draw_frame can skip
    // the whole layer with one check instead of scanning every polygon when
    // the layer isn't on screen at all.
    float min_x = HUGE_VAL, max_x = -HUGE_VAL, min_y = HUGE_VAL, max_y = -HUGE_VAL;
};

// Index value that marks a primitive-restart boundary in an outline_ebo.
// WebGL2 (like GLES 3.0) always treats the max value of the index type as a
// restart marker for indexed draws -- unlike desktop GL, there's no
// GL_PRIMITIVE_RESTART capability to glEnable and no way to disable it, so
// no setup call is needed beyond using this value.
constexpr uint32_t kRestartIndex = 0xFFFFFFFFu;

// GPU memory accounting behind the #renderStats readout (see
// update_render_stats). WebGL exposes no way to query driver-side allocation,
// so this tracks what we asked for: every glBufferData in this file goes
// through buffer_data_tracked and every glDeleteBuffers through
// delete_buffer_tracked, keyed on the buffer name so the running total stays
// right in the two cases a naive "add on upload" counter gets wrong --
// re-uploading into an existing name (glBufferData replaces the old
// allocation rather than adding to it), and clear_layers deleting the same
// InstancedBatch buffer once per layer that shares it (only the first erase
// finds anything). It counts requested byte sizes, so it excludes driver
// padding, the shader/program objects, and the default framebuffer.
std::unordered_map<GLuint, size_t> g_buffer_bytes;
uint64_t g_gpu_buffer_bytes = 0;
// Merge mode's coverage mask (see resize_canvas) -- the one texture big
// enough to matter, and it resizes with the window rather than the design.
uint64_t g_mask_tex_bytes = 0;

void buffer_data_tracked(GLenum target, GLuint name, GLsizeiptr size, const void* data, GLenum usage) {
    glBufferData(target, size, data, usage);
    size_t& slot = g_buffer_bytes[name];
    g_gpu_buffer_bytes -= slot;
    slot = (size_t)size;
    g_gpu_buffer_bytes += slot;
}

void delete_buffer_tracked(GLuint* name) {
    auto it = g_buffer_bytes.find(*name);
    if (it != g_buffer_bytes.end()) {
        g_gpu_buffer_bytes -= it->second;
        g_buffer_bytes.erase(it);
    }
    glDeleteBuffers(1, name);
}

// Parsed out of a single <properties>/<group-members> block in a .lyp file.
// Keyed in g_lyp_info by the (layer, datatype) Tag it applies to. Persists
// across GDS reloads (same as the old g_lyp_colors did) so re-opening/replacing
// the GDS file keeps previously-applied layer styling.
struct LypEntry {
    std::string name;
    // Display name of the enclosing top-level <properties> group in the .lyp
    // (e.g. "Metals", "Waveguide"), or empty for an ungrouped/flat entry. Used
    // only to organize the sidebar into collapsible categories; empty otherwise.
    std::string group;
    std::array<float, 4> fill_color{};
    std::array<float, 4> frame_color{};
    bool has_fill = false;
    bool has_frame = false;
    bool visible = true;
    int order = 0;
    // The entry's <dither-pattern>, as written ("I5", "C0"); empty for none.
    std::string pattern;
};

GLuint g_program = 0;
GLuint g_vao = 0;
GLint g_loc_position = -1;
GLint g_loc_i_col0 = -1;
GLint g_loc_i_col1 = -1;
GLint g_loc_i_translate = -1;
GLint g_loc_resolution = -1;
GLint g_loc_color = -1;
GLint g_loc_offset = -1;
GLint g_loc_zoom = -1;
GLint g_loc_use_pattern = -1;
GLint g_loc_pattern_layer = -1;
GLint g_loc_pattern_size = -1;
GLint g_loc_pattern_shift = -1;
GLint g_loc_pattern_phase = -1;

// Frame-time readout for the stats overlay: EMA of the delta between
// consecutive requestAnimationFrame timestamps. Only meaningful while frames
// are being produced back-to-back (pan/zoom); deltas over 500ms are idle
// gaps between interactions, not rendering time, and are skipped.
double g_last_frame_timestamp = 0.0;
float g_frame_ms_ema = 0.0f;

// Merge mode's GL objects (see draw_layer_merged): the coverage-mask program
// (kVertexShaderSrc + kMaskFragmentShaderSrc, so it needs its own copies of
// the camera uniforms), the composite program, and one screen-sized R8 mask
// texture + FBO reused by every merged layer every frame.
GLuint g_mask_program = 0;
GLint g_mask_loc_resolution = -1;
GLint g_mask_loc_offset = -1;
GLint g_mask_loc_zoom = -1;
GLuint g_comp_program = 0;
GLint g_comp_loc_fill_color = -1;
GLint g_comp_loc_frame_color = -1;
GLint g_comp_loc_use_pattern = -1;
GLint g_comp_loc_pattern_layer = -1;
GLint g_comp_loc_pattern_size = -1;
GLint g_comp_loc_pattern_shift = -1;
GLint g_comp_loc_pattern_phase = -1;
GLint g_comp_loc_show_fill = -1;
GLint g_comp_loc_mask_scale = -1;
GLuint g_mask_fbo = 0;
GLuint g_mask_tex = 0;
// Supersampling factor for the coverage mask (mask texture = canvas size *
// this) -- merge mode's anti-aliasing (see kCompositeFragmentShaderSrc).
// Recomputed per resize: drops to 1 if 2x the canvas would exceed
// GL_MAX_TEXTURE_SIZE (AA off, but never blank).
int g_mask_scale = 2;

// ---- Cached layer render (see draw_frame) ----------------------------------
// A full chip's layer pass costs what its geometry costs no matter what moved,
// so a camera that moves every frame pays it every frame: 128 million polygons
// measured over 600ms a frame on a fast GPU, and a drag is 60 of those a
// second. The geometry is not what changed, though -- only the camera is -- so
// the layer pass is rendered once into this texture and reprojected under the
// new camera while the gesture lasts (see kCacheFragmentShaderSrc), with one
// real render once it stops.
//
// Only the layers go in here. The grid under them and the labels, ports,
// markers, rulers and highlights over them are redrawn every frame at full
// sharpness: they cost almost nothing, they are the parts a stale pixel would
// actually mislead about, and the ruler especially has to track the cursor
// exactly.
GLuint g_cache_fbo = 0;
GLuint g_cache_tex = 0;
GLuint g_cache_program = 0;
GLint g_cache_loc_resolution = -1;
GLint g_cache_loc_offset = -1;
GLint g_cache_loc_zoom = -1;
GLint g_cache_loc_cache_resolution = -1;
GLint g_cache_loc_cache_offset = -1;
GLint g_cache_loc_cache_zoom = -1;
// Rendered larger than the canvas in each dimension, so a drag has somewhere
// to go before it reaches the edge of what was rendered. 1.5 is half a
// viewport of free travel in every direction for 2.25x the texels.
constexpr float kCacheMargin = 1.5f;
int g_cache_width = 0;
int g_cache_height = 0;
uint64_t g_cache_tex_bytes = 0;
// The camera the cache was rendered with, which is what the reprojection maps
// out of.
bool g_cache_filled = false;
float g_cache_zoom = 1.0f;
float g_cache_pan_x = 0.0f;
float g_cache_pan_y = 0.0f;
// Appearance the cache was rendered under. Compared per frame rather than
// hooked into every setter, so a toggle that changes what a layer looks like
// cannot leave a stale image behind by being forgotten here.
bool g_cache_infill = false;
bool g_cache_solid_fill = false;
// Bumped where geometry, visibility or colour changes -- the things there is
// no single value to compare.
uint64_t g_layer_epoch = 0;
uint64_t g_cache_epoch = 0;
// Set while the on-screen image is a reprojection rather than a real render,
// so draw_frame knows to keep asking for frames until the camera settles.
bool g_cache_stale = false;
double g_cache_stale_since_ms = 0.0;
// How long the camera must hold still before the cache is re-rendered. Long
// enough not to fire mid-gesture between two mouse moves, short enough that
// letting go feels like it sharpened immediately.
constexpr double kCacheSettleMs = 90.0;
// Below this many polygons in the layer pass the cache is not used at all: it
// would add a texture copy and a frame of staleness to a layout that was never
// slow.
//
// Deliberately not gated on frame time, which is the obvious choice and is
// wrong: the cache makes frames fast, a frame-time gate then switches it off,
// the frames go slow again, and the gate oscillates at whatever period the
// averaging gives it. The polygon count of the last real render measures the
// work the layer pass would have to do, and reprojecting does not change it.
// It is a rough stand-in for cost -- a polygon can be a rectangle or a
// thousand-point curve -- but it only has to be right about the order of
// magnitude, and it never feeds back on itself.
constexpr uint64_t kCacheMinPolygons = 5'000'000;

// The live value, so a test can force the cache off (or on) and compare the
// frame against the one the geometry draws directly -- see setCacheMinPolygons.
uint64_t g_cache_min_polygons = kCacheMinPolygons;

// The camera the previous frame drew with, which is how a frame tells a moving
// gesture from one that has stopped.
float g_prev_frame_zoom = -1.0f;
float g_prev_frame_pan_x = 0.0f;
float g_prev_frame_pan_y = 0.0f;
// What the last real render drew, so the debug readout keeps reporting the
// layers rather than going to zero for every reprojected frame.
uint64_t g_cache_stat_polygons = 0;
int g_cache_stat_layers = 0;
uint64_t g_cache_stat_draws = 0;

void invalidate_frame_cache() { g_layer_epoch++; }

// ---- Pick pass (see pick_snap_at) ------------------------------------------
// Nothing about the geometry survives on the CPU after uploadLayers -- only
// VBOs -- so the ruler's "what is near this point" question is answered by
// rasterizing that geometry again. The whole canvas is drawn into an integer
// framebuffer carrying, per fragment, what kind of thing it is and where in the
// world it sits, and read back once. Every mouse move after that is a search of
// g_pick_buffer around the cursor, with no GPU work at all.
//
// It used to draw a 33-pixel window around the cursor on every move instead,
// which sounds cheaper and is not: nothing culls below the layer level, so the
// window drew every outline on every layer it touched -- on a full chip, the
// whole layout, per mouse move. The canvas-sized pass costs about one frame,
// and only when what it shows goes stale: the camera moves, a layer is hidden
// or shown, the geometry changes, or the canvas resizes (see pick_cache_fresh).
GLuint g_pick_program = 0;
GLint g_pick_loc_resolution = -1;
GLint g_pick_loc_offset = -1;
GLint g_pick_loc_zoom = -1;
GLint g_pick_loc_id = -1;
GLuint g_pick_fbo = 0;
GLuint g_pick_tex = 0;
// Readback destination, RGBA per texel: (id, world x bits, world y bits, 1),
// rows bottom-up as glReadPixels returns them. Canvas-sized while measure mode
// has used it, and released when measure mode ends (see setMeasureMode).
std::vector<uint32_t> g_pick_buffer;
// Size of g_pick_tex, and what the buffer's contents were drawn under.
int g_pick_tex_width = 0;
int g_pick_tex_height = 0;
bool g_pick_filled = false;
float g_pick_zoom = 0.0f;
float g_pick_pan_x = 0.0f;
float g_pick_pan_y = 0.0f;
uint64_t g_pick_epoch = 0;

// Difference-highlight program state (see draw_diff_highlight). Shares the
// mask FBO and the composite pass's attribute-free fullscreen triangle with
// merge mode; only the fragment shader differs.
GLuint g_diff_program = 0;
GLint g_diff_loc_mask_scale = -1;
GLint g_diff_loc_color_a = -1;
GLint g_diff_loc_color_b = -1;
GLint g_diff_loc_threshold = -1;
// Present in the first layout and not the second, and the reverse. Red for
// gone, green for added, following every other diff a reader has seen.
constexpr float kDiffColorA[4] = {1.00f, 0.27f, 0.27f, 0.85f};
constexpr float kDiffColorB[4] = {0.30f, 1.00f, 0.45f, 0.85f};
// Coverage difference a pixel must show before it counts (see
// kDiffFragmentShaderSrc for why this exists and what it costs).
constexpr float kDiffThreshold = 0.2f;

// Background-grid program state (see kGridFragmentShaderSrc/draw_grid).
GLuint g_grid_program = 0;
GLint g_grid_loc_resolution = -1;
GLint g_grid_loc_zoom = -1;
GLint g_grid_loc_pan_mod = -1;
GLint g_grid_loc_spacing = -1;
GLint g_grid_loc_level_alpha = -1;
GLint g_grid_loc_color = -1;
GLint g_grid_loc_half_width = -1;

// On-screen pitch (px) the coarser of the grid's two decade levels is kept at
// or above, i.e. the pitch the finer level reaches just before the decade
// counter ticks over. The finer level rides a decade below this, fading out
// between kGridFadeMinPx and kGridFadeFullPx so it never gets dense enough to
// read as a wash -- the fade-out has to complete by kGridTargetPx / 10 for the
// decade crossing to be invisible (see kGridFragmentShaderSrc).
constexpr float kGridTargetPx = 110.0f;
constexpr float kGridFadeMinPx = 13.0f;
constexpr float kGridFadeFullPx = 55.0f;
// Half-width of a grid line before its 1px anti-aliasing ramp; the grid is
// meant to sit under the geometry, so it stays hairline-thin.
constexpr float kGridHalfWidthPx = 0.15f;
// Alpha ceiling for grid lines, drawn in the theme's ink color. Higher on light
// backgrounds, which is the opposite of what it looks like it should be: alpha
// blends in the framebuffer's sRGB-encoded values, and equal steps in those are
// worth far less perceived lightness near white than near black. Matching the
// dark theme's ~10 points of L* against a 0.98 background takes about 0.11
// alpha, so an alpha that reads as a faint grid on near-black vanishes outright
// on near-white -- these two are perceptual siblings, not a typo.
constexpr float kGridAlphaDark = 0.09f;
constexpr float kGridAlphaLight = 0.13f;

// Screen pixels the view rect is padded by on each side (see view_rect_for).
constexpr float kViewPadPx = 10.0f;

// Every fill pattern the shader can draw, in texture-array order: the
// built-in set (fill_patterns::builtins(), so index n is "In"), then the
// current .lyp's own patterns. g_lyp_custom_patterns maps a custom pattern's
// number (the n of "Cn") to its index here. Rebuilt by upload_fill_patterns.
std::vector<fill_patterns::Pattern> g_patterns;
std::unordered_map<int, int> g_lyp_custom_patterns;
// The current .lyp's <custom-dither-pattern>s as (number, bitmap), in file
// order; cleared and refilled by loadLypText.
std::vector<std::pair<int, fill_patterns::Pattern>> g_lyp_custom_list;
// The texture array holding g_patterns, bound to kPatternTextureUnit.
GLuint g_pattern_tex = 0;
constexpr int kPatternTextureUnit = 1;
// Added to gl_FragCoord before a pattern is tiled (see kFragmentShaderSrc):
// large enough that subtracting the layer cache's margin leaves it positive.
constexpr int kPatternPhase = 1 << 14;

std::vector<LayerBuffer> g_layers;
std::unordered_map<uint64_t, LypEntry> g_lyp_info;
int g_lyp_order_counter = 0;

// ---- Comparison slots -------------------------------------------------------
// Two layouts can be loaded into one viewer at once, drawn through one camera
// into one canvas. Slot 0 is the ordinary single-file case and behaves exactly
// as it did before slots existed; slot 1 only ever has anything in it when the
// embedder deliberately loads a second layout (see uploadLayers' trailing slot
// argument).
//
// This is deliberately *not* two renderers side by side. There is one camera,
// one viewport, one layer table and one set of view state, so there is nothing
// to keep in sync between the two layouts -- they cannot disagree about where
// the view is, because there is only one view. Everything a comparison needs
// (crossfading between them, differencing them per layer) is then just a draw
// decision here rather than a protocol between two independent viewers.
constexpr int kSlotCount = 2;

// Per-slot draw opacity, multiplied into every layer color at draw time. The
// crossfade the UI exposes is alpha[0] = 1-t, alpha[1] = t, so either end of
// the slider is a clean single-layout view and the middle is the overlay. A
// slot at 0 is skipped before any GL call rather than drawn transparent.
float g_slot_alpha[kSlotCount] = {1.0f, 1.0f};
// The crossfade the layer cache was rendered at (see g_cache_infill) -- here
// rather than with the other g_cache_* fields because kSlotCount is declared
// with the slots.
float g_cache_slot_alpha[kSlotCount] = {1.0f, 1.0f};

// Optional per-slot hue, off by default. Two revisions of one design are the
// same colors in the same places, so at a 50/50 blend they look like one
// layout; nudging each slot toward its own hue is the cheapest way to see
// which is which. Off by default because the .lyp palette is how layers are
// told apart, and this trades that away.
bool g_slot_tint = false;
constexpr float kSlotTint[kSlotCount][3] = {{1.00f, 0.45f, 0.35f}, {0.35f, 0.75f, 1.00f}};
// How far toward kSlotTint a tinted layer moves. Short of 1.0 so a tinted
// layout still carries some of its own layer colors.
constexpr float kSlotTintMix = 0.65f;

// Per-slot design bbox, whose union is g_bbox_* below. Kept separately so
// reloading one slot can recompute the union without the other slot's extent
// having to be re-derived from its geometry.
float g_slot_bbox[kSlotCount][4] = {{HUGE_VALF, -HUGE_VALF, HUGE_VALF, -HUGE_VALF},
                                    {HUGE_VALF, -HUGE_VALF, HUGE_VALF, -HUGE_VALF}};
uint64_t g_slot_polygons[kSlotCount] = {0, 0};
uint64_t g_slot_labels[kSlotCount] = {0, 0};

// Screen-space difference highlight (see draw_diff_highlight). Off by default.
bool g_diff_highlight = false;

// Total polygon count across all layers (set once in uploadLayers), used as
// the denominator for the "visible polygons" stat draw_frame recomputes
// every frame (see update_render_stats).
uint64_t g_total_polygons = 0;

float g_zoom = 1.0f;
float g_pan_x = 0.0f;
float g_pan_y = 0.0f;
int g_canvas_width = 0;
int g_canvas_height = 0;

// Camera state captured the last time the view was framed to the design
// (see uploadLayers) -- what the "Reset View" button restores.
float g_fit_zoom = 1.0f;
float g_fit_pan_x = 0.0f;
float g_fit_pan_y = 0.0f;

// Design bbox in world space, used to keep pan/zoom from wandering off into
// empty space. min > max (the HUGE_VALF/-HUGE_VALF sentinel pair) means "no
// geometry loaded yet" -- clamp_pan() is a no-op in that case.
float g_bbox_min_x = HUGE_VALF;
float g_bbox_max_x = -HUGE_VALF;
float g_bbox_min_y = HUGE_VALF;
float g_bbox_max_y = -HUGE_VALF;

// Zoom-out is bounded relative to the fit-to-window zoom, so how far you can
// back a design off depends on the design: 20x past fitting it is 20x past
// fitting it whether that is a die or a single cell.
constexpr float kMinZoomRatio = 0.05f;

// Zoom-in is bounded absolutely instead, in pixels per micron. It can be:
// every file's coordinates are normalized to microns at parse time (unit=1e-6
// in read_layout -- see update_scale_bar), so a pixels-per-micron number
// means the same thing in every layout, which a ratio against the fit zoom
// does not. A fit-relative ceiling let you in ~1nm deep on a small cell and
// only ~50nm deep on a full die, purely because the die's bbox is bigger.
//
// The value is the deepest zoom at which the scale bar still reads 2nm: at
// 60000 px/um the 120px-target bar lands exactly on 2nm and the grid's fine
// decade is 1nm drawn at a 60px pitch (one notch further in and both halve).
// That pair -- 2nm bar, 1nm grid -- is the intended bottom of the range, so
// the constant is pinned to it rather than to a round power of ten.
constexpr float kMaxZoomPxPerUm = 60000.0f;

bool g_dragging = false;
int g_last_mouse_x = 0;
int g_last_mouse_y = 0;

// Last known pointer position over the canvas, in canvas-relative pixels, and
// whether the pointer is over the canvas at all. Kept because the world point
// under the cursor is a function of both the pointer *and* the camera: zooming
// with the mouse held still moves the layout under it, so the readout has to be
// recomputable from a stored screen position rather than only on a move event.
float g_cursor_x = 0.0f;
float g_cursor_y = 0.0f;
bool g_cursor_inside = false;

// Ruler ("measure") tool state -- see setMeasureMode/on_mousedown. While the
// mode is active, clicks measure instead of pan: the first click anchors a
// ruler's start point, the line then tracks the cursor (g_measure_pending),
// and a second click finishes it into g_measurements. Measurements are
// world-space, so they stay glued to the geometry across pan/zoom; only the
// readout labels (one .measure-label per ruler inside #measureLabels,
// repositioned every draw_frame) live in screen space.
//
// A list rather than one ruler because the interesting questions are
// comparisons -- this gap against that one, this width at both ends of a taper
// -- and a tool that forgets the previous answer the moment you ask the next
// one makes you hold it in your head. Finished rulers outlive the mode too:
// once placed they're annotations on the layout, not a mode you're in.
struct Measurement {
    float x0, y0, x1, y1;
};
bool g_measure_mode = false;
std::vector<Measurement> g_measurements;
bool g_measure_pending = false;   // first point placed, waiting for the second click
float g_measure_x0 = 0.0f, g_measure_y0 = 0.0f;
float g_measure_x1 = 0.0f, g_measure_y1 = 0.0f;
GLuint g_measure_vbo = 0;

// Edge measurements ("Edges" mode, see setEdgeMode): two edges of the layout's
// own shapes and the angle between them, plus the closest distance between
// the two segments. The renderer cannot find an edge itself -- the pick pass
// gives a point on a line, not the line (see pick_snap_at) -- so viewer.js
// asks the inspect Worker, which holds the exact outlines, and hands the edge
// over with pickEdge. Doubles, since the readout is meant to be as exact as
// the file's database unit; the drawing narrows them to float like the rest.
struct EdgeSegment {
    double x0, y0, x1, y1;
};
struct EdgeMeasurement {
    EdgeSegment a, b;
};
bool g_edge_mode = false;
std::vector<EdgeMeasurement> g_edge_measurements;
bool g_edge_pending = false;  // first edge picked, waiting for the second
EdgeSegment g_edge_first{};
bool g_edge_hover_active = false;  // the edge a click would pick right now
EdgeSegment g_edge_hover{};

// Drops every edge measurement, the half-picked pair and the hover: every
// path that drops the rulers drops these with them.
void clear_edge_state() {
    g_edge_measurements.clear();
    g_edge_pending = false;
    g_edge_hover_active = false;
}

// Where the ruler would land if clicked right now, when that's a snap onto real
// geometry rather than the bare cursor position (see pick_snap_at). Drawn as a
// small square while measure mode is on, so the snap is something you aim with
// rather than something you discover afterwards in the numbers.
bool g_snap_active = false;
float g_snap_x = 0.0f, g_snap_y = 0.0f;

// Selected-cell highlight: the world-space boxes of whichever row the hierarchy
// panel has selected (see setCellHighlight / draw_cell_highlight), drawn as
// dashed outlines over the geometry. Clicking a row already frames that cell, but
// framing only answers "which shapes are it" while the camera stays put -- zoom
// out to see the cell in context and the answer is gone. The outlines are what
// survive panning and zooming away, which is what makes the tree readable
// *against* the layout rather than instead of it. Dashed because a solid
// rectangle at a layer's line weight is indistinguishable from a drawn shape --
// nothing in a layout file is dashed, so the dashes read as the viewer's own
// annotation rather than as something in the design.
//
// A list rather than one box because a row stands for every placement of a cell
// by one parent: a cell placed 40 times gets 40 outlines, one per copy, since a
// single box around all of them is a box around mostly other cells' geometry.
// Flat, 4 floats (minX, minY, maxX, maxY) per box.
std::vector<float> g_highlight_boxes;
GLuint g_highlight_vbo = 0;

// The shape a click selected, as world-space x/y pairs (see setSelection and
// draw_selection), its bounding box (minX, minY, maxX, maxY), and the slot it
// belongs to, so reloading that layout drops it. Empty when nothing is
// selected.
std::vector<float> g_selection_points;
float g_selection_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
int g_selection_slot = -1;
// The placement the pointer is over at the current pick level (see
// setHoverBox and draw_hover_box): minX, minY, maxX, maxY in world µm, and
// whether there is one. Solid and fainter than the dashed selection, so the
// two can be told apart when both are up.
float g_hover_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};
bool g_hover_box_on = false;

// The rest of a multi-selection (Shift+click), outlined like the main one:
// each polygon's world-space x/y pairs back to back in
// g_extra_selection_points, its pair count in g_extra_selection_counts.
std::vector<float> g_extra_selection_points;
std::vector<int> g_extra_selection_counts;

// Spotlight: boxes in world µm (minX, minY, maxX, maxY each), and
// everything outside all of them is dimmed toward the background (see
// draw_spotlight). Empty when it is off or nothing is selected.
std::vector<float> g_spotlight_boxes;
constexpr size_t kMaxSpotlightBoxes = 64;
constexpr float kSpotlightDim = 0.7f;

// When the selection is a text label rather than a shape: g_selection_points
// then holds its anchor alone, and this is the box its text is drawn in, as
// pixel offsets from the anchor (see stroke_font::text_box_px). The outline
// goes around that box at whatever the zoom is, as the text itself does.
bool g_selection_label = false;
float g_selection_label_box[4] = {0.0f, 0.0f, 0.0f, 0.0f};

// How far outside a selected label's text the outline runs, in pixels, so the
// dashes sit clear of the glyphs.
constexpr float kSelectionLabelPadPx = 3.0f;

// The outline's half-thickness, its dash and gap lengths, and the smallest box
// it is drawn around -- all in pixels, so it keeps the same weight and dash
// rhythm at every zoom (which is half of what stops it reading as geometry, the
// other half being that it's dashed at all), and a cell far smaller than its
// own outline still shows up as a mark you can aim the view at.
constexpr float kHighlightRingPx = 1.5f;
constexpr float kHighlightDashPx = 7.0f;
constexpr float kHighlightGapPx = 5.0f;
constexpr float kHighlightMinPx = 20.0f;

// Backstop on one frame's worth of outline vertices (floats). A selection can
// hold up to kMaxRowPlacements boxes, and a pathological one -- a thousand
// placements each larger than the viewport -- would otherwise rebuild a
// multi-megabyte buffer on every pan frame. Boxes past the ceiling are dropped
// for that frame; reaching it at all means the outlines are already a solid mat
// of dashes, where the thousandth box changes nothing anyone can see.
constexpr size_t kMaxHighlightVerts = 240000;

// "Go to Coordinate" flash: a crosshair dropped on the coordinate the view was
// just sent to, which fades out on its own a couple of seconds later. Panning
// to a coordinate leaves it at the centre of the screen with nothing to say
// which pixel it actually is -- and once the clamp in goToPoint has had its
// say, or the view is nudged afterwards, it isn't even the centre any more.
// The crosshair is what points at the spot; it expires rather than needing to
// be dismissed, because a pasted coordinate is a place you're being shown, not
// a selection you're holding (unlike the cell outlines, which are).
//
// Screen-sized like every other annotation here, with a gap at the middle so
// the crosshair frames the point instead of covering it.
float g_goto_x = 0.0f;
float g_goto_y = 0.0f;
double g_goto_start_ms = -1.0;  // negative: nothing flashing
GLuint g_goto_vbo = 0;
constexpr double kGotoHoldMs = 1300.0;  // full strength, then:
constexpr double kGotoFadeMs = 900.0;   // faded out over this
constexpr float kGotoGapPx = 7.0f;      // clear space either side of the point
constexpr float kGotoArmPx = 30.0f;     // where each arm ends
constexpr float kGotoRingPx = 14.0f;    // radius of the ring the arms cross
constexpr int kGotoRingSegments = 24;

bool g_frame_requested = false;
// The pending frame's handle, so destroyRenderer() can cancel it: a frame
// requested just before the context is destroyed would otherwise run its GL
// calls against a context that no longer exists.
long g_frame_handle = 0;

// Toggles the polygon fill (the "infill") on/off for every layer at once --
// see draw_frame and setShowInfill. Outlines are unaffected.
bool g_show_infill = false;
// With the fill on: a flat translucent fill instead of each layer's pattern
// (the Display panel's Fill: Solid). See setSolidFill.
bool g_solid_fill = false;
std::vector<SmallInstanceGroup> g_small_groups;
// Two triangles over the unit square, shared by every group's VAO.
GLuint g_unit_quad_vbo = 0;
GLint g_loc_box_mode = -1;
GLint g_loc_unit_box = -1;
GLint g_loc_small_px = -1;
// Solid mode draws the fill color a quarter more opaque than its stored
// alpha (0.4 -> 0.5 for an auto color): at the stored alpha a flat fill
// reads washed out over the light background. Hatch keeps the stored alpha,
// which its shader scales on its own.
constexpr float kSolidFillAlphaScale = 1.25f;

std::array<float, 4> solid_fill_color(std::array<float, 4> color) {
    if (g_solid_fill) color[3] = std::min(color[3] * kSolidFillAlphaScale, 1.0f);
    return color;
}

// Merge-overlaps mode: when on, each layer draws as the union of its polygons
// (screen-space coverage mask + composite pass, see draw_layer_merged) so
// edges interior to overlapping/abutting polygons disappear and only the
// layer's true boundary shows. Purely a render-time effect -- the parsed
// geometry is untouched, so toggling never re-parses or re-uploads anything.
bool g_merge_mode = false;

// Label rendering on/off (the panel's "Text" checkbox -- see setShowText).
// Off by default, like the other render-mode toggles: on a full chip the
// labels are dense enough to bury the geometry, so drawing them is opt-in.
bool g_show_text = false;

// Background reference grid on/off (the panel's "Grid" checkbox -- see
// setShowGrid/draw_grid). On by default, unlike the other render-mode toggles:
// it costs one fullscreen pass regardless of design size, and it is drawn
// faintly enough underneath everything else that it reads as part of the
// canvas rather than as something overlaid on the layout.
bool g_show_grid = true;

// Light/dark theme, pushed in by setTheme() from the viewer's theme block
// (viewer.js) once it has read VS Code's active theme, and again whenever the
// user switches themes. Dark is the default because that's what the panel and
// the page background are styled as before any JS runs (viewer.html).
//
// Everything the renderer draws that is background-dependent keys off these
// two: the color the canvas clears to, and the "ink" the ruler, the selected
// marker and the background grid are stroked in (white on near-black;
// near-black on white). The fallback layer palette reads g_light_theme
// directly (see default_color -- nearly half of it is too light to read
// against white). Colors that came from a .lyp are left exactly as authored
// either way: that file is the user's own deck, not our palette.
bool g_light_theme = false;
std::array<float, 3> g_bg_color = {0.06f, 0.06f, 0.07f};
std::array<float, 3> g_ink_color = {1.0f, 1.0f, 1.0f};
// The selected cell's ring. Its own color rather than the ink: red is the
// marker overlay's and ink is the ruler's, and a highlight that reused either
// would read as one of those. The two values are the --accent token from
// viewer.html, so the ring and the selected row in the panel are the same blue.
std::array<float, 3> g_highlight_color = {0.29f, 0.62f, 1.0f};

// Text GL state. One VBO holds every on-screen label's glyph segments as
// GL_LINES, grouped into one range per layer so each range can be drawn in the
// layer's own frame color. It is rebuilt whenever the view moves (the buffer
// only holds the labels currently in view) or the label/visibility state
// changes -- see rebuild_text_buffer / draw_text.
GLuint g_text_program = 0;
GLint g_text_loc_resolution = -1;
GLint g_text_loc_offset = -1;
GLint g_text_loc_zoom = -1;
GLint g_text_loc_color = -1;
GLuint g_text_vbo = 0;
struct TextRange {
    size_t layer_index;
    GLint first;
    GLsizei count;
};
std::vector<TextRange> g_text_ranges;
bool g_text_dirty = true;
// The world-space region the current buffer was built for, and the zoom it was
// built at. The glyph vertices themselves don't depend on the camera at all
// (the pixel offset is applied after it), so the only reason to rebuild is
// that the view moved somewhere the buffer has no labels for -- which is why
// the build region is deliberately larger than the viewport: ordinary panning
// then reuses the buffer instead of re-uploading it every frame.
// min > max is the never-built sentinel.
float g_text_built_min_x = HUGE_VALF;
float g_text_built_max_x = -HUGE_VALF;
float g_text_built_min_y = HUGE_VALF;
float g_text_built_max_y = -HUGE_VALF;
float g_text_built_zoom = -1.0f;
// Whether that build stopped at kMaxLabelsPerFrame -- see draw_text.
bool g_text_built_capped = false;
// Labels held across all layers (for the stats readout), and how many of them
// the last rebuild actually drew.
uint64_t g_total_labels = 0;
uint64_t g_labels_drawn = 0;

// ---- DRC/LVS marker overlay -------------------------------------------------
// Violation markers from a .lyrdb / ASCII DRC results database
// (parsed and flattened in JS -- see src/marker-parsers.js), drawn as a fixed
// red highlight after every layer, unaffected by layer visibility / infill /
// merge modes. Geometry is retained CPU-side (unlike layers) because
// visibility is per-category and selection changes need VBO rebuilds; marker
// counts are small (10^2-10^5 vertices) so a full rebuild on toggle is cheap.
// Rebuild is lazy: state changes set g_markers_dirty + request_redraw(), and
// draw_markers() rebuilds before drawing. The CPU-side state lives outside
// any g_gl_ready guard so headless Node runs can still exercise
// setMarkers()/getMarkerStats() without a GL context.
// Categories start hidden: a fresh marker load draws nothing until the user
// turns on the rulechecks they care about (a full DRC deck lighting up all at
// once is noise). viewer.js's checkboxes default to match.
struct MarkerCategoryGL {
    bool visible = false;
};
struct MarkerGeom {
    std::vector<float> poly_verts;        // ring vertices, x,y pairs, rings back-to-back
    std::vector<uint32_t> poly_counts;    // vertex count per ring
    std::vector<uint32_t> poly_item_ids;  // owning item per ring
    std::vector<float> edge_verts;        // packed segments, x0,y0,x1,y1 each
    std::vector<uint32_t> edge_item_ids;  // owning item per segment
    std::vector<int32_t> item_category;   // category index per item (size == item count)
    std::vector<float> item_bboxes;       // 4 floats per item (min>max sentinel = no geometry)
};
MarkerGeom g_markers;
std::vector<MarkerCategoryGL> g_marker_categories;
int g_selected_marker = -1;   // item id, -1 = none
// Overall overlay opacity (the panel's Opacity slider): scales every marker
// pass's alpha at draw time, so changing it never rebuilds VBOs.
float g_marker_opacity = 1.0f;
bool g_markers_dirty = false; // CPU state changed -> rebuild VBOs on next frame
GLuint g_marker_outline_vbo = 0;
GLuint g_marker_outline_ebo = 0; // restart-joined GL_LINE_LOOPs, one per ring
GLsizei g_marker_outline_index_count = 0;
GLuint g_marker_fill_vbo = 0; // triangulated translucent fill
GLsizei g_marker_fill_vertex_count = 0;
GLuint g_marker_edge_vbo = 0; // GL_LINES
GLsizei g_marker_edge_vertex_count = 0;
GLuint g_marker_sel_vbo = 0; // selected item's segments, redrawn on top in white
GLsizei g_marker_sel_vertex_count = 0;
// Edge end ticks have a constant on-screen length, so they're regenerated
// from this CPU copy of the currently-visible edge segments whenever g_zoom
// changed since the last build (edge counts are small).
std::vector<float> g_marker_visible_edges;
GLuint g_marker_tick_vbo = 0;
GLsizei g_marker_tick_vertex_count = 0;
float g_marker_tick_zoom = -1.0f;

bool markers_present() { return !g_markers.item_category.empty(); }

// ---- kfactory port overlay --------------------------------------------------
// The ports gdsfactory/kfactory wrote into the file (see kfactory_ports.hpp),
// expanded to world space through every placement during the parse (the
// worker's half -- collect_world_ports) and handed to this module through
// setPorts(). Each is drawn as a bar across the port's width, an arrow along
// the direction it faces and, close in, its name -- the same marks KLayout's
// gdsfactory plugin makes, so a photonics layout reads the same way in both.
//
// Like the markers, the CPU copy is what's kept and the vertices are rebuilt
// per frame: bar and arrow sizes are partly in pixels (a half-micron waveguide
// port has to stay visible from across the die), so they change with every
// zoom anyway, and culling to the view bounds the work.
struct WorldPort {
    float x, y;     // world position
    float dx, dy;   // unit direction the port faces
    float width;    // world width, 0 if unknown
    uint32_t type;  // index into g_port_types
};
std::vector<WorldPort> g_ports;
// Names packed back to back, sliced by g_port_name_offsets (size == count+1).
std::string g_port_name_chars;
std::vector<uint32_t> g_port_name_offsets;
std::vector<std::string> g_port_types;
// One RGB per type, decided once in setPorts from the type's name.
std::vector<std::array<float, 3>> g_port_type_colors;
bool g_ports_capped = false;
// g_ports[0, g_port_top_count) are the top cells' own ports; the rest are the
// placed cells', drawn only while few enough of them are on screen.
size_t g_port_top_count = 0;
// Off until the viewer's Display > Ports toggle turns it on (see showPorts in
// viewer.js).
bool g_show_ports = false;
GLuint g_port_vbo = 0;
GLuint g_port_text_vbo = 0;
// Ports drawn and named in the last frame (for the stats readout and tests).
uint32_t g_ports_drawn = 0;
uint32_t g_port_names_drawn = 0;
// Whether the last frame left the placed cells' ports out for being too many.
bool g_nested_ports_hidden = false;

// Screen-space sizing. The bar is at least kPortMinBarPx long so a port is a
// mark you can see and aim at from any zoom; the arrow is kPortArrowPx long
// or three quarters of the width, whichever is longer, so on a wide electrical
// pad it still reads as an arrow rather than a nick in the bar.
constexpr float kPortStrokePx = 1.5f;      // half-thickness of the bar and shaft
constexpr float kPortMinBarPx = 8.0f;
constexpr float kPortArrowPx = 14.0f;
constexpr float kPortHeadPx = 6.0f;
constexpr float kPortLabelGapPx = 6.0f;
// Names are only drawn while few enough ports are on screen to read them;
// past this the labels are a mat over the geometry, and the bars alone say
// where the ports are.
constexpr uint32_t kMaxPortNamesPerFrame = 300;
// The placed cells' ports are drawn only while at most this many are in view.
// Zoomed out on a photonic chip that is every straight's o1/o2, a carpet of
// arrows over the geometry, and the top cell's ports (always drawn) are the
// ones that say anything at that scale.
constexpr size_t kMaxNestedPortsInView = 3000;
constexpr size_t kMaxPortVertsPerFrame = 600000;  // floats

bool ports_present() { return !g_ports.empty(); }

std::string port_name(size_t i) {
    if (i + 1 >= g_port_name_offsets.size()) return std::string();
    uint32_t a = g_port_name_offsets[i], b = g_port_name_offsets[i + 1];
    if (b < a || b > g_port_name_chars.size()) return std::string();
    return g_port_name_chars.substr(a, b - a);
}

GLuint compile_shader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    return shader;
}

// Attribute locations are bound to fixed indices before linking (rather than
// queried after) so every program built from kVertexShaderSrc -- the main
// layer program and merge mode's mask program -- agrees on them: attribute
// enables, pointers, divisors, and the generic identity values set in
// init_gl are all per-index context/VAO state, so agreeing on indices lets
// draw_frame switch programs without redoing any of that setup. Harmless for
// programs that don't declare these names (the composite pass has no
// attributes at all).
constexpr GLuint kAttrPosition = 0;
constexpr GLuint kAttrICol0 = 1;
constexpr GLuint kAttrICol1 = 2;
constexpr GLuint kAttrITranslate = 3;
// The label program's per-vertex pixel offset (see kTextVertexShaderSrc). Its
// own index rather than a reused one, so enabling it can't disturb the
// instancing attributes' divisors or generic values.
constexpr GLuint kAttrTextOffset = 4;

GLuint link_program(const char* vs_src, const char* fs_src) {
    GLuint program = glCreateProgram();
    glAttachShader(program, compile_shader(GL_VERTEX_SHADER, vs_src));
    glAttachShader(program, compile_shader(GL_FRAGMENT_SHADER, fs_src));
    glBindAttribLocation(program, kAttrPosition, "a_position");
    glBindAttribLocation(program, kAttrICol0, "a_iCol0");
    glBindAttribLocation(program, kAttrICol1, "a_iCol1");
    glBindAttribLocation(program, kAttrITranslate, "a_iTranslate");
    glBindAttribLocation(program, kAttrTextOffset, "a_offset");
    glLinkProgram(program);
    return program;
}

// False in environments with no real WebGL2-capable canvas -- notably plain
// Node, which is how parseGdsToLayers()'s CPU half is exercised for headless
// parse-path testing (see test/wasm-build.js).
// main() checks this before touching any further GL/DOM state so that
// non-graphical testing still works after this file's GL init runs
// automatically at module load.
bool g_gl_ready = false;
// The context init_gl created, kept so destroyRenderer() can release it
// explicitly rather than waiting for the canvas to be collected.
EMSCRIPTEN_WEBGL_CONTEXT_HANDLE g_ctx = 0;

// Rebuilds g_patterns from the built-in set plus the .lyp's own patterns and,
// once the GL context exists, uploads them into the pattern texture array:
// one R8 layer per pattern, each kMaxSize square with the pattern in its
// top-left corner (the shader tiles only the pattern's own width and height).
// Runs at init and whenever a .lyp is loaded or unloaded.
void upload_fill_patterns() {
    g_patterns = fill_patterns::builtins();
    g_lyp_custom_patterns.clear();
    for (const auto& [number, pattern] : g_lyp_custom_list) {
        g_lyp_custom_patterns[number] = (int)g_patterns.size();
        g_patterns.push_back(pattern);
    }
    if (!g_pattern_tex) return;

    constexpr int kSide = fill_patterns::kMaxSize;
    std::vector<uint8_t> texels(g_patterns.size() * kSide * kSide);
    for (size_t i = 0; i < g_patterns.size(); i++) {
        const auto& bits = g_patterns[i].bits;
        for (int k = 0; k < kSide * kSide; k++) texels[i * kSide * kSide + k] = bits[k] ? 255 : 0;
    }
    // Rows of kSide bytes are already 4-byte aligned, so the default unpack
    // alignment holds.
    glActiveTexture(GL_TEXTURE0 + kPatternTextureUnit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, g_pattern_tex);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R8, kSide, kSide, (GLsizei)g_patterns.size(), 0, GL_RED,
                 GL_UNSIGNED_BYTE, texels.data());
    // texelFetch ignores filtering, but the texture still has to be complete:
    // the default minification filter wants mipmaps, and without them every
    // fetch reads zero.
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
    // Everything else binds its textures on unit 0 without selecting it.
    glActiveTexture(GL_TEXTURE0);
}

bool init_gl() {
    EmscriptenWebGLContextAttributes attrs;
    emscripten_webgl_init_context_attributes(&attrs);
    attrs.majorVersion = 2;
    attrs.minorVersion = 0;
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE ctx = emscripten_webgl_create_context(kCanvasTarget, &attrs);
    if (ctx <= 0) return false;
    if (emscripten_webgl_make_context_current(ctx) != EMSCRIPTEN_RESULT_SUCCESS) return false;
    g_ctx = ctx;

    g_program = link_program(shaders::kVertexShaderSrc, shaders::kFragmentShaderSrc);

    g_loc_position = kAttrPosition;
    g_loc_i_col0 = kAttrICol0;
    g_loc_i_col1 = kAttrICol1;
    g_loc_i_translate = kAttrITranslate;
    g_loc_resolution = glGetUniformLocation(g_program, "u_resolution");
    g_loc_color = glGetUniformLocation(g_program, "u_color");
    g_loc_offset = glGetUniformLocation(g_program, "u_offset");
    g_loc_zoom = glGetUniformLocation(g_program, "u_zoom");
    g_loc_box_mode = glGetUniformLocation(g_program, "u_boxMode");
    g_loc_unit_box = glGetUniformLocation(g_program, "u_unitBox");
    g_loc_small_px = glGetUniformLocation(g_program, "u_smallPx");
    g_loc_use_pattern = glGetUniformLocation(g_program, "u_usePattern");
    g_loc_pattern_layer = glGetUniformLocation(g_program, "u_patternLayer");
    g_loc_pattern_size = glGetUniformLocation(g_program, "u_patternSize");
    g_loc_pattern_shift = glGetUniformLocation(g_program, "u_patternShift");
    g_loc_pattern_phase = glGetUniformLocation(g_program, "u_patternPhase");
    glUseProgram(g_program);
    glUniform1i(glGetUniformLocation(g_program, "u_patterns"), kPatternTextureUnit);

    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);

    // Generic (array-disabled) values for the per-instance affine attributes:
    // the identity map, so static (non-instanced) draws -- which never enable
    // these arrays -- pass a_position straight through (see kVertexShaderSrc).
    // These are context state, not VAO state, so setting them once here holds
    // for every later draw that leaves the arrays disabled.
    if (g_loc_i_col0 >= 0) glVertexAttrib2f(g_loc_i_col0, 1.0f, 0.0f);
    if (g_loc_i_col1 >= 0) glVertexAttrib2f(g_loc_i_col1, 0.0f, 1.0f);
    if (g_loc_i_translate >= 0) glVertexAttrib2f(g_loc_i_translate, 0.0f, 0.0f);

    // Label overlay program (see draw_text). Same camera uniforms as the layer
    // program plus the per-vertex pixel offset that keeps glyphs a constant
    // on-screen size.
    g_text_program = link_program(shaders::kTextVertexShaderSrc, shaders::kTextFragmentShaderSrc);
    g_text_loc_resolution = glGetUniformLocation(g_text_program, "u_resolution");
    g_text_loc_offset = glGetUniformLocation(g_text_program, "u_offset");
    g_text_loc_zoom = glGetUniformLocation(g_text_program, "u_zoom");
    g_text_loc_color = glGetUniformLocation(g_text_program, "u_color");

    // Merge mode's two extra programs (see draw_layer_merged). The composite
    // program's sampler is bound to texture unit 0 once here.
    g_mask_program = link_program(shaders::kVertexShaderSrc, shaders::kMaskFragmentShaderSrc);
    g_mask_loc_resolution = glGetUniformLocation(g_mask_program, "u_resolution");
    g_mask_loc_offset = glGetUniformLocation(g_mask_program, "u_offset");
    g_mask_loc_zoom = glGetUniformLocation(g_mask_program, "u_zoom");

    g_comp_program = link_program(shaders::kCompositeVertexShaderSrc, shaders::kCompositeFragmentShaderSrc);
    g_comp_loc_fill_color = glGetUniformLocation(g_comp_program, "u_fillColor");
    g_comp_loc_frame_color = glGetUniformLocation(g_comp_program, "u_frameColor");
    g_comp_loc_use_pattern = glGetUniformLocation(g_comp_program, "u_usePattern");
    g_comp_loc_pattern_layer = glGetUniformLocation(g_comp_program, "u_patternLayer");
    g_comp_loc_pattern_size = glGetUniformLocation(g_comp_program, "u_patternSize");
    g_comp_loc_pattern_shift = glGetUniformLocation(g_comp_program, "u_patternShift");
    g_comp_loc_pattern_phase = glGetUniformLocation(g_comp_program, "u_patternPhase");
    g_comp_loc_show_fill = glGetUniformLocation(g_comp_program, "u_showFill");
    g_comp_loc_mask_scale = glGetUniformLocation(g_comp_program, "u_maskScale");
    glUseProgram(g_comp_program);
    glUniform1i(glGetUniformLocation(g_comp_program, "u_mask"), 0);
    glUniform1i(glGetUniformLocation(g_comp_program, "u_patterns"), kPatternTextureUnit);

    glGenTextures(1, &g_pattern_tex);
    upload_fill_patterns();

    // Reprojects the cached layer render under a moved camera (see the
    // g_cache_* declarations). Its storage is allocated in resize_canvas,
    // since it is sized from the canvas.
    g_cache_program = link_program(shaders::kCompositeVertexShaderSrc, shaders::kCacheFragmentShaderSrc);
    g_cache_loc_resolution = glGetUniformLocation(g_cache_program, "u_resolution");
    g_cache_loc_offset = glGetUniformLocation(g_cache_program, "u_offset");
    g_cache_loc_zoom = glGetUniformLocation(g_cache_program, "u_zoom");
    g_cache_loc_cache_resolution = glGetUniformLocation(g_cache_program, "u_cacheResolution");
    g_cache_loc_cache_offset = glGetUniformLocation(g_cache_program, "u_cacheOffset");
    g_cache_loc_cache_zoom = glGetUniformLocation(g_cache_program, "u_cacheZoom");
    glUseProgram(g_cache_program);
    glUniform1i(glGetUniformLocation(g_cache_program, "u_cache"), 0);

    glGenTextures(1, &g_cache_tex);
    glBindTexture(GL_TEXTURE_2D, g_cache_tex);
    // LINEAR: a reprojection almost never lands on texel centres, and the
    // alternative is the image crawling as it is dragged.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_cache_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_cache_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_cache_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    g_diff_program = link_program(shaders::kCompositeVertexShaderSrc, shaders::kDiffFragmentShaderSrc);
    g_diff_loc_mask_scale = glGetUniformLocation(g_diff_program, "u_maskScale");
    g_diff_loc_color_a = glGetUniformLocation(g_diff_program, "u_colorA");
    g_diff_loc_color_b = glGetUniformLocation(g_diff_program, "u_colorB");
    g_diff_loc_threshold = glGetUniformLocation(g_diff_program, "u_threshold");
    glUseProgram(g_diff_program);
    glUniform1i(glGetUniformLocation(g_diff_program, "u_mask"), 0);

    // Background grid (see draw_grid) -- shares the composite pass's
    // attribute-free fullscreen triangle. Array uniforms are queried by their
    // first element, which is the location the whole array is set through.
    g_grid_program = link_program(shaders::kCompositeVertexShaderSrc, shaders::kGridFragmentShaderSrc);
    g_grid_loc_resolution = glGetUniformLocation(g_grid_program, "u_resolution");
    g_grid_loc_zoom = glGetUniformLocation(g_grid_program, "u_zoom");
    g_grid_loc_pan_mod = glGetUniformLocation(g_grid_program, "u_panMod[0]");
    g_grid_loc_spacing = glGetUniformLocation(g_grid_program, "u_spacing[0]");
    g_grid_loc_level_alpha = glGetUniformLocation(g_grid_program, "u_levelAlpha[0]");
    g_grid_loc_color = glGetUniformLocation(g_grid_program, "u_color");
    g_grid_loc_half_width = glGetUniformLocation(g_grid_program, "u_halfWidthPx");

    // The mask texture's storage is (re)allocated at the canvas size in
    // resize_canvas; only the texture object and its FBO attachment are
    // created here.
    // LINEAR, not NEAREST: the composite pass reads the mask with bilinear
    // taps so coverage varies continuously as the true edge moves sub-texel
    // -- the anti-aliasing depends on it (see kCompositeFragmentShaderSrc).
    glGenTextures(1, &g_mask_tex);
    glBindTexture(GL_TEXTURE_2D, g_mask_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_mask_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_mask_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_mask_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Pick target (see run_pick_pass). RGBA32UI rather than a float format
    // because it's color-renderable in core WebGL2 while RGBA32F needs
    // EXT_color_buffer_float; world positions ride through it as raw bits.
    // Integer textures can only be sampled NEAREST, and this one is never
    // sampled at all -- only glReadPixels'd -- but the filter still has to be
    // set or the texture is incomplete.
    g_pick_program = link_program(shaders::kPickVertexShaderSrc, shaders::kPickFragmentShaderSrc);
    g_pick_loc_resolution = glGetUniformLocation(g_pick_program, "u_resolution");
    g_pick_loc_offset = glGetUniformLocation(g_pick_program, "u_offset");
    g_pick_loc_zoom = glGetUniformLocation(g_pick_program, "u_zoom");
    g_pick_loc_id = glGetUniformLocation(g_pick_program, "u_pickId");
    glGenTextures(1, &g_pick_tex);
    glBindTexture(GL_TEXTURE_2D, g_pick_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // 1x1 for the completeness check below; ensure_pick_target sizes it to
    // the canvas the first time a snap needs it.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, 1, 1, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, nullptr);
    glGenFramebuffers(1, &g_pick_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_pick_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_pick_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        // Ruler snapping is an addition to a tool that works without it, so a
        // driver that won't render to RGBA32UI loses the snap and nothing else:
        // pick_snap_at reports no hit and every point lands where clicked.
        EM_ASM({ console.warn('[GDS] pick FBO incomplete; ruler snapping is off'); });
        glDeleteFramebuffers(1, &g_pick_fbo);
        g_pick_fbo = 0;
    } else {
        g_pick_tex_width = 1;
        g_pick_tex_height = 1;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    glEnable(GL_BLEND);
    // Standard source-over for color, but the destination alpha is deliberately
    // driven to stay saturated rather than being blended the same way.
    //
    // The canvas is created with the emscripten defaults, which include
    // alpha=true and premultipliedAlpha=true, so the browser composites the
    // drawing buffer over the page as premultiplied: what you see is
    // fbColor + (1 - fbAlpha) * pageBackground. A plain
    // glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA) applies to the alpha
    // channel too, so every semi-transparent draw pulls fbAlpha *below* the 1.0
    // the clear wrote (alpha 0.13 over an opaque pixel leaves 0.887), and the
    // compositor then adds 11% of the page background back on top of it. On a
    // dark page that add-back is invisible; on a light one it is nearly as
    // bright as the pixel it is diluting, so anything drawn in dark ink at low
    // alpha -- the background grid especially -- washes back out to within a
    // percent of the background and disappears. GL_ONE for the alpha source
    // keeps fbAlpha at 1 everywhere, making the canvas fully opaque and the
    // compositing step a no-op, so low-alpha ink reads the same in both themes.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    return true;
}

// Mirrors the old JS per-layer color fallback hash (viewer.js:151-156) for
// layers with no matching .lyp entry.
std::array<float, 4> default_color(uint32_t layer, uint32_t datatype) {
    // Fold datatype into the seed so two datatypes on the same layer number
    // don't collapse to one fallback color. datatype 0 leaves seed == layer,
    // preserving the exact colors this used before datatype support existed.
    uint32_t seed = layer + datatype * 97u;
    float r = (float)((seed * 65) % 200 + 55) / 255.0f;
    float g = (float)((seed * 115) % 200 + 55) / 255.0f;
    float b = (float)((seed * 175) % 200 + 55) / 255.0f;
    // The band above is 55..254 per channel -- picked to stand out against a
    // near-black background, which puts about half of it (every layer whose
    // hash lands high in the band) at a relative luminance over 0.6, i.e.
    // invisible on white. Halving all three channels keeps each layer's hue
    // and saturation exactly (it's a value-only change in HSV, so layers stay
    // as distinguishable from each other as they were) and moves the band to
    // 27..127, which reads on white the way the original reads on black.
    if (g_light_theme) {
        r *= 0.5f;
        g *= 0.5f;
        b *= 0.5f;
    }
    return {r, g, b, 0.8f};
}

// The fill pattern a layer draws with: the one its .lyp entry names, if that
// names a pattern that exists, else one from the automatic cycle. The
// automatic choice depends only on the layer and datatype, so a layer keeps
// its pattern from one file to the next and in both halves of a comparison,
// and consecutive layer numbers -- which is how overlapping layers are
// usually numbered -- always differ. The row shift separates two layers that
// land on the same pattern: a .lyp entry's position in the file, or a value
// derived from the same seed.
void resolve_layer_pattern(LayerBuffer& layer, const LypEntry* entry) {
    const uint32_t seed = layer.layer + layer.datatype * 97u;
    int index = -1;
    std::string name;
    if (entry && entry->pattern.size() > 1) {
        char kind = entry->pattern[0];
        char* end = nullptr;
        long n = strtol(entry->pattern.c_str() + 1, &end, 10);
        if (end && *end == '\0' && n >= 0) {
            if (kind == 'I' && n < fill_patterns::builtin_count()) {
                index = (int)n;
            } else if (kind == 'C') {
                auto it = g_lyp_custom_patterns.find((int)n);
                if (it != g_lyp_custom_patterns.end()) index = it->second;
            }
            if (index >= 0) name = entry->pattern;
        }
    }
    if (index < 0) {
        index = fill_patterns::auto_pattern(seed);
        name = "I" + std::to_string(index);
    }
    layer.pattern = index;
    layer.pattern_name = name;
    layer.pattern_shift = entry ? entry->order : (int)(seed % 16u);
}

// The bitmap a layer's fill draws with. The index is checked because a .lyp
// reload can shrink g_patterns before every layer has been re-resolved.
const fill_patterns::Pattern& pattern_of(const LayerBuffer& layer) {
    if (layer.pattern >= 0 && layer.pattern < (int)g_patterns.size()) return g_patterns[layer.pattern];
    return g_patterns[1];  // "I1", hollow
}

// Resolves a layer's fill/frame color + fill pattern from g_lyp_info (falling
// back to the hash color above for layers with no .lyp entry, or for the
// half of a fill/frame pair that's missing from the entry). Deliberately does
// not touch layer.visible: a theme switch recolors through here (the fallback
// palette depends on the theme), and resetting visibility would throw away
// every layer checkbox the user had set.
void resolve_layer_colors(LayerBuffer& layer) {
    auto it = g_lyp_info.find(layer.tag());
    resolve_layer_pattern(layer, it == g_lyp_info.end() ? nullptr : &it->second);
    if (it == g_lyp_info.end()) {
        std::array<float, 4> base = default_color(layer.layer, layer.datatype);
        layer.fill_color = {base[0], base[1], base[2], 0.4f};
        layer.frame_color = {base[0], base[1], base[2], 0.9f};
        return;
    }
    const LypEntry& e = it->second;
    std::array<float, 4> base = default_color(layer.layer, layer.datatype);
    if (e.has_fill) {
        layer.fill_color = e.fill_color;
    } else if (e.has_frame) {
        layer.fill_color = {e.frame_color[0], e.frame_color[1], e.frame_color[2], 0.45f};
    } else {
        layer.fill_color = {base[0], base[1], base[2], 0.4f};
    }
    if (e.has_frame) {
        layer.frame_color = e.frame_color;
    } else if (e.has_fill) {
        layer.frame_color = {e.fill_color[0], e.fill_color[1], e.fill_color[2], 0.9f};
    } else {
        layer.frame_color = {base[0], base[1], base[2], 0.9f};
    }
}

// Colors plus the visibility the .lyp asks for -- what a fresh load or a .lyp
// (re)load applies, as opposed to the color-only pass a theme switch needs.
void apply_layer_colors(LayerBuffer& layer) {
    resolve_layer_colors(layer);
    auto it = g_lyp_info.find(layer.tag());
    layer.visible = it == g_lyp_info.end() ? true : it->second.visible;
}

void apply_lyp_to_layers() {
    invalidate_frame_cache();
    for (LayerBuffer& layer : g_layers) apply_layer_colors(layer);
    // A .lyp can hide layers, and the label buffer only holds visible ones.
    g_text_dirty = true;
}

std::string rgba_to_css(const std::array<float, 4>& c) {
    char buf[64];
    snprintf(buf, sizeof(buf), "rgba(%d,%d,%d,%.3f)", (int)std::lround(c[0] * 255.0f),
             (int)std::lround(c[1] * 255.0f), (int)std::lround(c[2] * 255.0f), c[3]);
    return buf;
}

// Triangulation for filled rendering, in two tiers.
//
// GDS geometry is overwhelmingly convex -- rectangles above all -- and a convex
// polygon needs no clipping at all: a fan from any vertex is already a valid
// triangulation, in one linear pass. That path carries the bulk of a real
// layout, so it is worth the O(n) convexity test to find it.
//
// Everything else goes to mapbox's earcut, which beats a hand-rolled ear
// clipper on exactly the shapes that are expensive: it z-order hashes the
// vertices above ~80 points so a candidate ear is checked against nearby
// vertices instead of the whole ring. It also handles, without special-casing,
// the degenerate inputs real layouts contain -- the self-touching "comb" slits
// tools emit to represent holes, duplicated and collinear points, and
// zero-width bridges.
//
// Still capped, because earcut is not immune either: a maximally concave
// polygon costs ~15 ms at 16k points and grows worse than linearly past that.
// Over the cap the caller falls back to fracture(). Appends triangle vertex
// indices (into pts) to out_indices; leaves it untouched (empty, if previously
// cleared by the caller) on failure.
constexpr uint64_t kMaxTriangulatePoints = 16384;

// Piece size the fracture() fallback cuts to when a polygon is over that cap.
// Much smaller than the cap: cost per piece is what matters there, and the cuts
// are also what split away the degeneracies that sent the polygon over.
constexpr uint64_t kFracturePieceSize = 512;

// Signed area x2 of triangle (o,a,b): > 0 when the turn o->a->b is CCW.
inline double tri_cross(const Vec2& o, const Vec2& a, const Vec2& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

// Zero-copy views handing gdstk's point array to earcut in place. earcut asks a
// ring only for value_type/size()/operator[], and a polygon only for
// empty()/size()/operator[] -- and we always have exactly one ring, since GDS
// conveys holes as comb slits in the outer boundary rather than as inner rings.
struct EarcutRing {
    using value_type = Vec2;
    const Vec2* points = nullptr;
    std::size_t n = 0;
    std::size_t size() const { return n; }
    const Vec2& operator[](std::size_t i) const { return points[i]; }
};

struct EarcutPolygon {
    EarcutRing ring;
    bool empty() const { return ring.n == 0; }
    std::size_t size() const { return 1; }
    const EarcutRing& operator[](std::size_t) const { return ring; }
};

void triangulate(const Array<Vec2>& pts, std::vector<uint32_t>& out_indices) {
    uint64_t n = pts.count;
    if (n < 3 || n > kMaxTriangulatePoints) return;

    // Convex iff every turn goes the same way as the overall winding. Collinear
    // turns (cross == 0) don't break a fan -- they just contribute a zero-area
    // triangle, which rasterizes to nothing.
    double area2 = 0;
    for (uint64_t i = 0; i < n; i++) {
        const Vec2& a = pts[i];
        const Vec2& b = pts[(i + 1) % n];
        area2 += a.x * b.y - b.x * a.y;
    }
    bool convex = true;
    for (uint64_t i = 0; i < n && convex; i++) {
        double cross = tri_cross(pts[(i + n - 1) % n], pts[i], pts[(i + 1) % n]);
        convex = area2 >= 0 ? cross >= 0 : cross <= 0;
    }
    if (convex) {
        // Fanned in reverse for a clockwise ring, so every triangle this
        // function emits is CCW no matter how the polygon was wound. Nothing
        // downstream depends on that today -- fill draws as GL_TRIANGLES with
        // face culling off -- but earcut normalizes winding on its own path,
        // and one consistent orientation is worth a loop that costs nothing.
        for (uint64_t i = 1; i + 1 < n; i++) {
            uint32_t b = (uint32_t)i;
            uint32_t c = (uint32_t)(i + 1);
            out_indices.push_back(0);
            out_indices.push_back(area2 >= 0 ? b : c);
            out_indices.push_back(area2 >= 0 ? c : b);
        }
        return;
    }

    // Reused across calls so the node pool survives: build_layer_entry runs this
    // hundreds of thousands of times, and mapbox::earcut() -- the convenience
    // wrapper -- allocates a fresh pool per call. Safe because nothing here is
    // re-entrant: build_layer_entry triangulates one polygon at a time, and its
    // fracture() fallback re-enters only after this has returned.
    static mapbox::detail::Earcut<uint32_t> earcut;
    EarcutPolygon polygon;
    polygon.ring.points = pts.items;
    polygon.ring.n = (std::size_t)n;
    earcut(polygon);
    out_indices.insert(out_indices.end(), earcut.indices.begin(), earcut.indices.end());
}

// Named for what it requires of the caller: the markup must be ours. Every
// current caller passes a snprintf of numbers plus static tags. Anything
// carrying a filename, a gdstk string or a host-supplied message is not
// trusted and must not come through here -- see set_labelled_text below,
// which exists because that distinction was missed once already.
void set_inner_html_trusted(const char* id, const std::string& html) {
    val el = dom_root().call<val>("getElementById", std::string(id));
    if (!el.isNull() && !el.isUndefined()) el.set("innerHTML", html);
}

void set_inner_text(const char* id, const std::string& text) {
    val el = dom_root().call<val>("getElementById", std::string(id));
    if (!el.isNull() && !el.isUndefined()) el.set("innerText", text);
}

// A bold label, a line break, then `text` as an actual text node.
//
// Built node by node rather than by concatenating into innerHTML because
// `text` is untrusted: it carries filenames, gdstk error strings and messages
// handed in by the host, and the host's own can come straight from a ?src=
// query parameter. Concatenated into innerHTML that is an injection sink, and
// the panel being display:none does not help -- innerHTML parses and inserts
// regardless, so an <img onerror> in it still runs. createTextNode cannot
// produce an element no matter what the string contains.
//
// createElement comes off `document`, not dom_root(): the root here is
// usually a ShadowRoot, which has no createElement of its own, and nodes made
// by the document insert into a shadow root perfectly well.
void set_labelled_text(const char* id, const char* label, const std::string& text) {
    val el = dom_root().call<val>("getElementById", std::string(id));
    if (el.isNull() || el.isUndefined()) return;

    val document = val::global("document");
    el.set("textContent", std::string(""));

    val bold = document.call<val>("createElement", std::string("b"));
    bold.set("textContent", std::string(label));
    el.call<void>("appendChild", bold);
    el.call<void>("appendChild", document.call<val>("createElement", std::string("br")));
    el.call<void>("appendChild", document.call<val>("createTextNode", text));
}

// dbuPerMicron is always 1.0 now -- gdstk's read_gds()/read_oas() are called
// with unit=1e-6, which normalizes every file's coordinates to microns at
// parse time (see parseGdsToLayers), so the old per-file scale factor the JS
// scale bar used to divide by no longer varies.
void update_scale_bar() {
    const double target_pixel_width = 120.0;
    double microns_value = target_pixel_width / g_zoom;
    if (!(microns_value > 0) || !std::isfinite(microns_value)) return;

    double magnitude = std::pow(10.0, std::floor(std::log10(microns_value)));
    double normalized = microns_value / magnitude;
    double step = magnitude;
    if (normalized >= 5) step = 5 * magnitude;
    else if (normalized >= 2) step = 2 * magnitude;
    double final_bar_pixels = step * g_zoom;

    val scale_bar = dom_root().call<val>("getElementById", std::string("scaleBar"));
    if (!scale_bar.isNull() && !scale_bar.isUndefined()) {
        scale_bar["style"].set("width", std::to_string(final_bar_pixels) + "px");
    }

    char buf[64];
    if (step >= 1000) {
        snprintf(buf, sizeof(buf), "%.1f mm", step / 1000.0);
    } else if (step >= 1) {
        snprintf(buf, sizeof(buf), "%.0f \xC2\xB5m", step);  // µm, UTF-8
    } else {
        snprintf(buf, sizeof(buf), "%.0f nm", step * 1000.0);
    }
    set_inner_text("scaleLabel", buf);
}

// Inverse of the vertex shader's camera transform (see kVertexShaderSrc):
// canvas-relative pixel coordinates -> world coordinates. Same math on_wheel
// inlines for its zoom-around-cursor anchor.
void screen_to_world(float screen_x, float screen_y, float& world_x, float& world_y) {
    float px = screen_x - (float)g_canvas_width * 0.5f;
    float py = (float)g_canvas_height * 0.5f - screen_y;
    world_x = g_pan_x + px / g_zoom;
    world_y = g_pan_y + py / g_zoom;
}

// Forward camera transform: world -> canvas-relative pixel coordinates. Used
// to pin the measure label to the ruler midpoint on every redraw.
void world_to_screen(float world_x, float world_y, float& screen_x, float& screen_y) {
    screen_x = (world_x - g_pan_x) * g_zoom + (float)g_canvas_width * 0.5f;
    screen_y = (float)g_canvas_height * 0.5f - (world_y - g_pan_y) * g_zoom;
}

// World units are always microns (see update_scale_bar's dbuPerMicron note);
// picks nm/µm/mm to keep the number readable. %.4g rather than a fixed
// precision so short distances don't drown in trailing zeros.
std::string format_distance_um(double microns) {
    char buf[64];
    if (microns >= 1000.0) {
        snprintf(buf, sizeof(buf), "%.4g mm", microns / 1000.0);
    } else if (microns >= 1.0) {
        snprintf(buf, sizeof(buf), "%.4g \xC2\xB5m", microns);  // µm, UTF-8
    } else {
        snprintf(buf, sizeof(buf), "%.4g nm", microns * 1000.0);
    }
    return buf;
}

// The finer of the background grid's two decade pitches, in microns -- i.e.
// what one grid square currently means (see draw_grid, which draws this pitch
// and ten times it). Pulled out of draw_grid because the pointer readout
// formats itself against the same number: the digits worth showing are exactly
// the ones the grid on screen can distinguish. 0 for a degenerate zoom.
double grid_fine_spacing() {
    const double zoom = (double)g_zoom;
    if (!(zoom > 0.0) || !std::isfinite(zoom)) return 0.0;
    const double fine = std::pow(10.0, std::floor(std::log10((double)kGridTargetPx / zoom)));
    if (!(fine > 0.0) || !std::isfinite(fine)) return 0.0;
    return fine;
}

// How many decimals the pointer coordinate is written with at the current
// zoom -- see format_coord_pair below for why that is the grid's business.
// Split out because the clipboard form (getCoordinateTextAt) has to
// agree with it digit for digit: copying a coordinate that reads differently
// from the one on screen is copying a different number as far as anyone
// reading it is concerned.
int coord_readout_decimals() {
    double step = grid_fine_spacing();
    if (!(step > 0.0)) step = 1.0;
    // Exact: step is a power of ten by construction.
    const int decade = (int)std::lround(std::log10(step));
    return std::clamp(1 - decade, 0, 6);
}

// The pointer readout's "X: … Y: …" line. Always microns -- the unit the whole
// viewer works in -- rather than switching to nm or mm the way the scale bar and
// the ruler do. Those two report one distance at a time, where the unit is free
// to follow the magnitude; this reports a position you watch while moving the
// pointer, and a unit that changes underneath it means two readings taken
// seconds apart aren't comparable without noticing that the suffix moved.
//
// Zoom still decides the precision, just not the unit: the number of decimals
// resolves a tenth of the background grid's current step, so the digits on
// screen are the ones the grid can distinguish and no more. Unlike the ruler's
// %.4g that count is fixed for both halves of the pair, since a decimal point
// that shifts as the pointer crosses zero is unreadable.
std::string format_coord_pair(double x_um, double y_um) {
    const int decimals = coord_readout_decimals();
    char buf[128];
    // µm, UTF-8.
    snprintf(buf, sizeof(buf), "X: %.*f  Y: %.*f \xC2\xB5m", decimals, x_um, decimals, y_um);
    return buf;
}

// Rewrites #coordReadout (viewer.html) with the world coordinate under the
// pointer, or hides it when the pointer isn't over the canvas. Called from
// every event that can move the world under the cursor -- the pointer moving,
// and the camera moving beneath a stationary pointer (wheel zoom, "go to").
void update_coord_readout() {
    if (!g_gl_ready) return;
    val el = dom_root().call<val>("getElementById", std::string("coordReadout"));
    if (el.isNull() || el.isUndefined()) return;
    if (!g_cursor_inside) {
        el["classList"].call<void>("add", std::string("hidden"));
        return;
    }
    float wx, wy;
    screen_to_world(g_cursor_x, g_cursor_y, wx, wy);
    el.set("textContent", format_coord_pair(wx, wy));
    el["classList"].call<void>("remove", std::string("hidden"));
}

// The world coordinate at a canvas pixel, as clipboard text. Called with the
// position of a right-click, which is why it takes one rather than reading the
// tracked pointer: the menu answers for the pixel that was clicked, and nothing
// has to stay true about where the pointer wandered while the menu was open.
//
// Canvas pixels are CSS pixels here -- resize_canvas sizes the buffer from the
// canvas element's clientWidth/Height with no devicePixelRatio scaling -- so a
// mouse event's canvas-relative position goes straight in.
//
// "X=…, Y=…" rather than the readout's "X: … Y: … µm" because a copied
// coordinate is going somewhere: back into "Go to Coordinate", into a script,
// into a message to whoever asked where the short was. That shape is one the
// parser on the other end already reads (coord-parse.js), and it stays readable
// as prose; the trailing unit does not survive that round trip, and every
// number this viewer produces is microns anyway.
//
// The digits are the readout's, so what lands on the clipboard is what was on
// screen -- more would be precision the zoom never showed anyone.
std::string getCoordinateTextAt(double screen_x, double screen_y) {
    float wx, wy;
    screen_to_world((float)screen_x, (float)screen_y, wx, wy);
    const int decimals = coord_readout_decimals();
    char buf[128];
    snprintf(buf, sizeof(buf), "X=%.*f, Y=%.*f", decimals, (double)wx, decimals, (double)wy);
    return buf;
}

// One ruler's readout: the distance, then its components and the angle it runs
// at. The angle is signed and measured from +x through the ruler's own
// direction (first point to second), so it answers "what angle did I draw
// this at" rather than folding two opposite directions onto one number.
std::string measure_label_html(const Measurement& m) {
    double dx = (double)m.x1 - m.x0;
    double dy = (double)m.y1 - m.y0;
    double dist = std::sqrt(dx * dx + dy * dy);
    std::string html = "<b>" + format_distance_um(dist) + "</b><br>\xCE\x94x " +
                       format_distance_um(std::fabs(dx)) + " \xC2\xB7 \xCE\x94y " +
                       format_distance_um(std::fabs(dy));  // Δx · Δy
    if (dist > 0.0) {
        char buf[32];
        // ∠, degrees. A zero-length ruler has no direction to report.
        snprintf(buf, sizeof(buf), " \xC2\xB7 \xE2\x88\xA0 %.1f\xC2\xB0",
                 std::atan2(dy, dx) * 180.0 / 3.14159265358979323846);
        html += buf;
    }
    return html;
}

// ---- Edge geometry -----------------------------------------------------------
// What an edge pair is drawn and labelled from, worked out in one place so the
// drawing, the label and getEdgeMeasurements cannot disagree.
struct EdgeGeometry {
    // The angle between the two edges as lines, folded into [0, 90].
    double acute_deg = 0.0;
    // The angle the arc is drawn through: between the rays from the lines'
    // intersection towards each edge's midpoint, so it is the opening the
    // user is looking at (a taper's, a corner's interior). Either acute_deg
    // or its supplement.
    double arc_deg = 0.0;
    bool parallel = false;
    // Where the lines meet, when they do.
    double ix = 0.0, iy = 0.0;
    // The closest points between the two segments, and their distance (0
    // when the segments touch or cross).
    double pax = 0.0, pay = 0.0, pbx = 0.0, pby = 0.0;
    double distance = 0.0;
};

// Closest point to (px, py) on segment s, and the squared distance to it.
double closest_on_segment(const EdgeSegment& s, double px, double py, double& cx, double& cy) {
    const double dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    const double len2 = dx * dx + dy * dy;
    double t = len2 > 0.0 ? ((px - s.x0) * dx + (py - s.y0) * dy) / len2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    cx = s.x0 + t * dx;
    cy = s.y0 + t * dy;
    return (px - cx) * (px - cx) + (py - cy) * (py - cy);
}

EdgeGeometry edge_geometry(const EdgeSegment& a, const EdgeSegment& b) {
    constexpr double kDeg = 180.0 / 3.14159265358979323846;
    EdgeGeometry g;
    const double ax = a.x1 - a.x0, ay = a.y1 - a.y0;
    const double bx = b.x1 - b.x0, by = b.y1 - b.y0;
    const double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
    const double cross = ax * by - ay * bx;
    const double dot = ax * bx + ay * by;
    g.acute_deg = std::atan2(std::fabs(cross), std::fabs(dot)) * kDeg;
    // Parallel to within what a database unit can express over a 10 mm edge;
    // anything closer is a line meeting the other kilometres away.
    g.parallel = !(la > 0.0 && lb > 0.0) || std::fabs(cross) <= 1e-10 * la * lb;
    g.arc_deg = g.acute_deg;

    // Segment intersection, which is also the closest-points answer when it
    // lies on both segments.
    bool crossing = false;
    if (!g.parallel) {
        const double t = ((b.x0 - a.x0) * by - (b.y0 - a.y0) * bx) / cross;
        const double u = ((b.x0 - a.x0) * ay - (b.y0 - a.y0) * ax) / cross;
        g.ix = a.x0 + t * ax;
        g.iy = a.y0 + t * ay;
        const double eps = 1e-12;
        crossing = t >= -eps && t <= 1.0 + eps && u >= -eps && u <= 1.0 + eps;
        const double mid_ax = (a.x0 + a.x1) * 0.5 - g.ix, mid_ay = (a.y0 + a.y1) * 0.5 - g.iy;
        const double mbx = (b.x0 + b.x1) * 0.5 - g.ix, mby = (b.y0 + b.y1) * 0.5 - g.iy;
        const double ra = std::hypot(mid_ax, mid_ay), rb = std::hypot(mbx, mby);
        if (ra > 0.0 && rb > 0.0) {
            const double c = (mid_ax * mbx + mid_ay * mby) / (ra * rb);
            g.arc_deg = std::acos(std::clamp(c, -1.0, 1.0)) * kDeg;
        }
    }
    if (crossing) {
        g.pax = g.pbx = g.ix;
        g.pay = g.pby = g.iy;
        g.distance = 0.0;
        return g;
    }
    // Otherwise the closest pair has an endpoint of one segment in it.
    double best = HUGE_VAL;
    auto consider = [&](const EdgeSegment& s, double px, double py, bool point_on_a) {
        double cx, cy;
        const double d2 = closest_on_segment(s, px, py, cx, cy);
        if (d2 >= best) return;
        best = d2;
        if (point_on_a) {
            g.pax = px; g.pay = py; g.pbx = cx; g.pby = cy;
        } else {
            g.pax = cx; g.pay = cy; g.pbx = px; g.pby = py;
        }
    };
    consider(b, a.x0, a.y0, true);
    consider(b, a.x1, a.y1, true);
    consider(a, b.x0, b.y0, false);
    consider(a, b.x1, b.y1, false);
    g.distance = std::sqrt(best);
    return g;
}

// An angle in degrees with up to three decimals and no trailing zeros: 90°,
// 37.5°, 26.565°.
std::string format_degrees(double deg) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", deg);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s + "\xC2\xB0";  // °
}

// An edge pair's readout: the angle the arc shows, its supplement, and the
// closest distance between the edges.
std::string edge_label_html(const EdgeMeasurement& m) {
    const EdgeGeometry g = edge_geometry(m.a, m.b);
    std::string html;
    if (g.parallel) {
        html = "<b>" + format_degrees(0.0) + "</b> parallel";
    } else {
        html = "<b>\xE2\x88\xA0 " + format_degrees(g.arc_deg) + "</b> (" + format_degrees(180.0 - g.arc_deg) + ")";
    }
    html += "<br>closest " + (g.distance > 0.0 ? format_distance_um(g.distance) : std::string("0 (edges meet)"));
    return html;
}

// The first edge on its own, while the second is being chosen: its length and
// the direction it runs, folded into [0, 180) since an edge has no direction.
std::string edge_first_label_html(const EdgeSegment& s) {
    const double dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    double deg = std::atan2(dy, dx) * 180.0 / 3.14159265358979323846;
    if (deg < 0.0) deg += 180.0;
    if (deg >= 180.0) deg -= 180.0;
    return "<b>" + format_distance_um(std::hypot(dx, dy)) + "</b> \xC2\xB7 \xE2\x88\xA0 " + format_degrees(deg) +
           "<br>click a second edge";
}

// Where an edge pair's label sits: on the closest-distance line when the
// edges are apart, else just outside the arc.
void edge_label_anchor(const EdgeMeasurement& m, float& wx, float& wy) {
    const EdgeGeometry g = edge_geometry(m.a, m.b);
    if (g.distance > 0.0) {
        wx = (float)((g.pax + g.pbx) * 0.5);
        wy = (float)((g.pay + g.pby) * 0.5);
        return;
    }
    wx = (float)g.ix;
    wy = (float)g.iy;
}

// Repositions/re-fills one .measure-label per ruler at that ruler's midpoint,
// inside #measureLabels (viewer.html). Called from draw_frame so the labels
// follow their world-space rulers across pan/zoom with no event plumbing of
// their own; the divs are created and removed here as the ruler count changes,
// since there is no fixed number of them any more. Edge pairs (and a first
// edge waiting for its second) get labels in the same container, after the
// rulers'.
void update_measure_labels() {
    val document = val::global("document");
    val container = dom_root().call<val>("getElementById", std::string("measureLabels"));
    if (container.isNull() || container.isUndefined()) return;

    const size_t rulers = g_measurements.size() + (g_measure_pending ? 1 : 0);
    const size_t needed = rulers + g_edge_measurements.size() + (g_edge_pending ? 1 : 0);
    val children = container["children"];  // live collection
    while (children["length"].as<size_t>() < needed) {
        val div = document.call<val>("createElement", std::string("div"));
        div.set("className", std::string("measure-label"));
        container.call<void>("appendChild", div);
    }
    while (children["length"].as<size_t>() > needed) {
        container.call<void>("removeChild", container["lastElementChild"]);
    }
    if (needed == 0) return;

    for (size_t i = rulers; i < needed; i++) {
        const size_t e = i - rulers;
        val el = children[(unsigned)i];
        float wx, wy;
        if (e < g_edge_measurements.size()) {
            el.set("innerHTML", edge_label_html(g_edge_measurements[e]));
            edge_label_anchor(g_edge_measurements[e], wx, wy);
        } else {
            el.set("innerHTML", edge_first_label_html(g_edge_first));
            wx = (float)((g_edge_first.x0 + g_edge_first.x1) * 0.5);
            wy = (float)((g_edge_first.y0 + g_edge_first.y1) * 0.5);
        }
        float sx, sy;
        world_to_screen(wx, wy, sx, sy);
        el["style"].set("left", std::to_string(sx) + "px");
        el["style"].set("top", std::to_string(sy) + "px");
    }
    for (size_t i = 0; i < rulers; i++) {
        const Measurement m = i < g_measurements.size()
                                  ? g_measurements[i]
                                  : Measurement{g_measure_x0, g_measure_y0, g_measure_x1, g_measure_y1};
        val el = children[(unsigned)i];
        el.set("innerHTML", measure_label_html(m));
        float sx, sy;
        world_to_screen((m.x0 + m.x1) * 0.5f, (m.y0 + m.y1) * 0.5f, sx, sy);
        el["style"].set("left", std::to_string(sx) + "px");
        el["style"].set("top", std::to_string(sy) + "px");
    }
}

// A ruler's line segment plus a short perpendicular tick at each endpoint, at a
// constant on-screen length (so the world size divides by zoom).
void append_measure_verts(std::vector<float>& verts, const Measurement& m) {
    verts.insert(verts.end(), {m.x0, m.y0, m.x1, m.y1});
    float dx = m.x1 - m.x0;
    float dy = m.y1 - m.y0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0.0f) return;
    float tick = 6.0f / g_zoom;  // 6px half-length ticks
    float nx = -dy / len * tick;
    float ny = dx / len * tick;
    verts.insert(verts.end(), {m.x0 - nx, m.y0 - ny, m.x0 + nx, m.y0 + ny,
                               m.x1 - nx, m.y1 - ny, m.x1 + nx, m.y1 + ny});
}

// Half-width of the open square drawn around a snapped point, in pixels.
constexpr float kSnapMarkerPx = 5.0f;

// The snap indicator: a small open square around the point a click would land
// on. Constant on-screen size like the ticks, so it reads the same at any zoom.
void append_snap_marker(std::vector<float>& verts, float x, float y) {
    const float r = kSnapMarkerPx / g_zoom;
    const float cx[4] = {x - r, x + r, x + r, x - r};
    const float cy[4] = {y - r, y - r, y + r, y + r};
    for (int i = 0; i < 4; i++) {
        const int k = (i + 1) & 3;
        verts.insert(verts.end(), {cx[i], cy[i], cx[k], cy[k]});
    }
}

// Draws every ruler -- the finished ones and the one being placed -- plus the
// snap indicator, in one call. Reuses the layer shader: the instance
// attributes' generic identity values (see init_gl) pass positions through, and
// u_usePattern=0 gives a solid line. The VBO is small and re-uploaded whenever
// anything moves.
void draw_measure_line() {
    std::vector<float> verts;
    for (const Measurement& m : g_measurements) append_measure_verts(verts, m);
    if (g_measure_pending) {
        append_measure_verts(verts, {g_measure_x0, g_measure_y0, g_measure_x1, g_measure_y1});
    }
    if (g_measure_mode && g_snap_active) append_snap_marker(verts, g_snap_x, g_snap_y);
    if (verts.empty()) return;

    if (!g_measure_vbo) glGenBuffers(1, &g_measure_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_measure_vbo);
    buffer_data_tracked(GL_ARRAY_BUFFER, g_measure_vbo, (GLsizeiptr)(verts.size() * sizeof(float)),
                        verts.data(), GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glUniform4f(g_loc_color, g_ink_color[0], g_ink_color[1], g_ink_color[2], 0.95f);
    glUniform1f(g_loc_use_pattern, 0.0f);
    glDrawArrays(GL_LINES, 0, (GLsizei)(verts.size() / 2));
}

GLuint g_edge_vbo = 0;

// A picked edge, drawn three pixels wide (the line and one either side of
// it): a 1 px line in the highlight color over a 1 px outline of the same
// edge is easy to miss.
void append_edge_verts(std::vector<float>& verts, const EdgeSegment& s) {
    const double dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    const double len = std::hypot(dx, dy);
    if (!(len > 0.0)) return;
    const double nx = -dy / len / g_zoom, ny = dx / len / g_zoom;
    for (int k = -1; k <= 1; k++) {
        verts.insert(verts.end(), {(float)(s.x0 + k * nx), (float)(s.y0 + k * ny), (float)(s.x1 + k * nx),
                                   (float)(s.y1 + k * ny)});
    }
}

// The construction for an edge pair, faint: each edge extended to where the
// two lines meet, and an arc there through the angle the label reports. Left
// out when the lines meet far from both edges (nearly parallel ones), where
// the extensions would cross the whole layout to show an arc nobody can see
// next to the edges.
void append_edge_construction(std::vector<float>& verts, const EdgeMeasurement& m, const EdgeGeometry& g) {
    if (g.parallel) return;
    const double max_ = (m.a.x0 + m.a.x1) * 0.5, may = (m.a.y0 + m.a.y1) * 0.5;
    const double mbx = (m.b.x0 + m.b.x1) * 0.5, mby = (m.b.y0 + m.b.y1) * 0.5;
    const double reach = std::max({std::hypot(m.a.x1 - m.a.x0, m.a.y1 - m.a.y0),
                                   std::hypot(m.b.x1 - m.b.x0, m.b.y1 - m.b.y0), std::hypot(mbx - max_, mby - may)});
    if (std::hypot((max_ + mbx) * 0.5 - g.ix, (may + mby) * 0.5 - g.iy) > 4.0 * reach) return;

    // Each edge's nearer end to the intersection, joined to it; nothing to
    // draw when the intersection is on the edge already.
    for (const EdgeSegment* s : {&m.a, &m.b}) {
        double cx, cy;
        if (closest_on_segment(*s, g.ix, g.iy, cx, cy) * (double)g_zoom * (double)g_zoom < 1.0) continue;
        verts.insert(verts.end(), {(float)g.ix, (float)g.iy, (float)cx, (float)cy});
    }

    // The arc, from the ray towards edge a's midpoint round to the one towards
    // edge b's, the short way.
    const double uax = max_ - g.ix, uay = may - g.iy, ubx = mbx - g.ix, uby = mby - g.iy;
    if (!(std::hypot(uax, uay) > 0.0 && std::hypot(ubx, uby) > 0.0)) return;
    const double start = std::atan2(uay, uax);
    const double sweep = (uax * uby - uay * ubx >= 0.0 ? 1.0 : -1.0) * g.arc_deg * 3.14159265358979323846 / 180.0;
    const double r = 28.0 / g_zoom;
    constexpr int kSteps = 32;
    for (int i = 0; i < kSteps; i++) {
        const double t0 = start + sweep * i / kSteps, t1 = start + sweep * (i + 1) / kSteps;
        verts.insert(verts.end(), {(float)(g.ix + r * std::cos(t0)), (float)(g.iy + r * std::sin(t0)),
                                   (float)(g.ix + r * std::cos(t1)), (float)(g.iy + r * std::sin(t1))});
    }
}

// Draws the edge measurements: the picked edges in the highlight color (and
// the hovered one fainter), the construction faint in ink, and the closest
// distance as a ruler. Same shader setup as draw_measure_line.
void draw_edge_measurements() {
    std::vector<float> edges, hover, construction, rulers;
    for (const EdgeMeasurement& m : g_edge_measurements) {
        append_edge_verts(edges, m.a);
        append_edge_verts(edges, m.b);
        const EdgeGeometry g = edge_geometry(m.a, m.b);
        append_edge_construction(construction, m, g);
        if (g.distance > 0.0) {
            append_measure_verts(rulers, {(float)g.pax, (float)g.pay, (float)g.pbx, (float)g.pby});
        }
    }
    if (g_edge_pending) append_edge_verts(edges, g_edge_first);
    if (g_edge_mode && g_edge_hover_active) append_edge_verts(hover, g_edge_hover);
    if (edges.empty() && hover.empty() && construction.empty() && rulers.empty()) return;

    if (!g_edge_vbo) glGenBuffers(1, &g_edge_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_edge_vbo);
    glEnableVertexAttribArray(g_loc_position);
    glUniform1f(g_loc_use_pattern, 0.0f);
    auto draw = [](const std::vector<float>& verts, const std::array<float, 3>& rgb, float alpha) {
        if (verts.empty()) return;
        buffer_data_tracked(GL_ARRAY_BUFFER, g_edge_vbo, (GLsizeiptr)(verts.size() * sizeof(float)), verts.data(),
                            GL_DYNAMIC_DRAW);
        glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glUniform4f(g_loc_color, rgb[0], rgb[1], rgb[2], alpha);
        glDrawArrays(GL_LINES, 0, (GLsizei)(verts.size() / 2));
    };
    draw(construction, g_ink_color, 0.5f);
    draw(hover, g_highlight_color, 0.55f);
    draw(edges, g_highlight_color, 1.0f);
    draw(rulers, g_ink_color, 0.95f);
}

bool marker_item_visible(uint32_t item_id) {
    if (item_id >= g_markers.item_category.size()) return false;
    int32_t cat = g_markers.item_category[item_id];
    // Out-of-range category (shouldn't happen; flattenMarkerModel guarantees
    // valid indices) draws rather than silently vanishing.
    if (cat < 0 || (size_t)cat >= g_marker_categories.size()) return true;
    return g_marker_categories[(size_t)cat].visible;
}

void delete_marker_gl_buffers() {
    auto del = [](GLuint& buf) {
        if (buf) {
            delete_buffer_tracked(&buf);
            buf = 0;
        }
    };
    del(g_marker_outline_vbo);
    del(g_marker_outline_ebo);
    del(g_marker_fill_vbo);
    del(g_marker_edge_vbo);
    del(g_marker_sel_vbo);
    del(g_marker_tick_vbo);
    g_marker_outline_index_count = 0;
    g_marker_fill_vertex_count = 0;
    g_marker_edge_vertex_count = 0;
    g_marker_sel_vertex_count = 0;
    g_marker_tick_vertex_count = 0;
    g_marker_tick_zoom = -1.0f;
    g_marker_visible_edges.clear();
}

// Rebuilds every marker VBO from g_markers, skipping items whose category is
// hidden. Polygons get a restart-joined LINE_LOOP outline EBO (same trick as
// LayerBuffer.outline_ebo) plus ear-clipped fill triangles; edges get one
// GL_LINES buffer; the selected item's segments are additionally copied into
// g_marker_sel_vbo for the white emphasis pass.
void rebuild_marker_buffers() {
    std::vector<float> outline_verts;
    std::vector<uint32_t> outline_indices;
    std::vector<float> fill_verts;
    std::vector<float> sel_verts;
    g_marker_visible_edges.clear();

    std::vector<Vec2> ring_pts;
    std::vector<uint32_t> tri_indices;

    size_t cursor = 0; // float index into poly_verts
    for (size_t r = 0; r < g_markers.poly_counts.size(); r++) {
        uint32_t count = g_markers.poly_counts[r];
        const float* pts = g_markers.poly_verts.data() + cursor;
        cursor += (size_t)count * 2;
        if (cursor > g_markers.poly_verts.size()) break; // malformed payload
        uint32_t item = g_markers.poly_item_ids[r];
        // The selected item's white emphasis draws even when its category is
        // hidden -- selection is explicit intent, and with categories hidden
        // by default a browser click must still show *something* to zoom to.
        bool visible = marker_item_visible(item);
        bool selected = (int)item == g_selected_marker;
        if (!visible && !selected) continue;

        if (visible) {
            uint32_t first = (uint32_t)(outline_verts.size() / 2);
            for (uint32_t k = 0; k < count; k++) {
                outline_verts.push_back(pts[k * 2]);
                outline_verts.push_back(pts[k * 2 + 1]);
                outline_indices.push_back(first + k);
            }
            outline_indices.push_back(kRestartIndex);

            // Fill via the existing ear clipper -- it takes gdstk's
            // Array<Vec2>, so wrap the ring in a non-owning view (never
            // clear()ed).
            ring_pts.clear();
            for (uint32_t k = 0; k < count; k++) {
                ring_pts.push_back({(double)pts[k * 2], (double)pts[k * 2 + 1]});
            }
            Array<Vec2> view = {};
            view.items = ring_pts.data();
            view.count = ring_pts.size();
            view.capacity = ring_pts.size();
            tri_indices.clear();
            triangulate(view, tri_indices);
            for (uint32_t idx : tri_indices) {
                fill_verts.push_back((float)ring_pts[idx].x);
                fill_verts.push_back((float)ring_pts[idx].y);
            }
        }

        if (selected) {
            for (uint32_t k = 0; k < count; k++) {
                uint32_t kn = (k + 1) % count;
                sel_verts.push_back(pts[k * 2]);
                sel_verts.push_back(pts[k * 2 + 1]);
                sel_verts.push_back(pts[kn * 2]);
                sel_verts.push_back(pts[kn * 2 + 1]);
            }
        }
    }

    for (size_t s = 0; s < g_markers.edge_item_ids.size(); s++) {
        if ((s + 1) * 4 > g_markers.edge_verts.size()) break; // malformed payload
        uint32_t item = g_markers.edge_item_ids[s];
        const float* e = g_markers.edge_verts.data() + s * 4;
        if (marker_item_visible(item)) {
            g_marker_visible_edges.insert(g_marker_visible_edges.end(), e, e + 4);
        }
        if ((int)item == g_selected_marker) sel_verts.insert(sel_verts.end(), e, e + 4);
    }

    auto upload = [](GLuint& vbo, const std::vector<float>& data) {
        if (data.empty()) {
            if (vbo) {
                delete_buffer_tracked(&vbo);
                vbo = 0;
            }
            return;
        }
        if (!vbo) glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        buffer_data_tracked(GL_ARRAY_BUFFER, vbo, (GLsizeiptr)(data.size() * sizeof(float)), data.data(),
                            GL_STATIC_DRAW);
    };

    upload(g_marker_outline_vbo, outline_verts);
    if (outline_verts.empty()) {
        if (g_marker_outline_ebo) {
            delete_buffer_tracked(&g_marker_outline_ebo);
            g_marker_outline_ebo = 0;
        }
        g_marker_outline_index_count = 0;
    } else {
        if (!g_marker_outline_ebo) glGenBuffers(1, &g_marker_outline_ebo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_marker_outline_ebo);
        buffer_data_tracked(GL_ELEMENT_ARRAY_BUFFER, g_marker_outline_ebo,
                            (GLsizeiptr)(outline_indices.size() * sizeof(uint32_t)), outline_indices.data(),
                            GL_STATIC_DRAW);
        g_marker_outline_index_count = (GLsizei)outline_indices.size();
    }
    upload(g_marker_fill_vbo, fill_verts);
    g_marker_fill_vertex_count = (GLsizei)(fill_verts.size() / 2);
    upload(g_marker_edge_vbo, g_marker_visible_edges);
    g_marker_edge_vertex_count = (GLsizei)(g_marker_visible_edges.size() / 2);
    upload(g_marker_sel_vbo, sel_verts);
    g_marker_sel_vertex_count = (GLsizei)(sel_verts.size() / 2);
    g_marker_tick_zoom = -1.0f; // visible edge set changed -> regenerate ticks
}

// Short perpendicular ticks at each visible edge's endpoints (same 6px
// half-length math as the measure-line ticks) so 1px edge markers stay
// findable when zoomed out. Zoom-dependent, so rebuilt into a small dynamic
// VBO whenever g_zoom changed since the last build.
void build_marker_ticks() {
    std::vector<float> ticks;
    ticks.reserve(g_marker_visible_edges.size() * 2);
    float tick = 6.0f / g_zoom;
    for (size_t i = 0; i + 3 < g_marker_visible_edges.size(); i += 4) {
        float x0 = g_marker_visible_edges[i];
        float y0 = g_marker_visible_edges[i + 1];
        float x1 = g_marker_visible_edges[i + 2];
        float y1 = g_marker_visible_edges[i + 3];
        float dx = x1 - x0;
        float dy = y1 - y0;
        float len = std::sqrt(dx * dx + dy * dy);
        // Degenerate (point-like) edge: arbitrary horizontal tick.
        float nx = tick, ny = 0.0f;
        if (len > 0.0f) {
            nx = -dy / len * tick;
            ny = dx / len * tick;
        }
        const float quad[8] = {x0 - nx, y0 - ny, x0 + nx, y0 + ny, x1 - nx, y1 - ny, x1 + nx, y1 + ny};
        ticks.insert(ticks.end(), quad, quad + 8);
    }
    if (!g_marker_tick_vbo) glGenBuffers(1, &g_marker_tick_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_marker_tick_vbo);
    buffer_data_tracked(GL_ARRAY_BUFFER, g_marker_tick_vbo, (GLsizeiptr)(ticks.size() * sizeof(float)),
                        ticks.data(), GL_DYNAMIC_DRAW);
    g_marker_tick_vertex_count = (GLsizei)(ticks.size() / 2);
    g_marker_tick_zoom = g_zoom;
}

// Draws the marker overlay. Called from draw_frame after the layer loop
// (above all layers, below the ruler) with g_program active and the camera
// uniforms already set; like draw_measure_line, the instance attributes'
// generic identity values pass positions through and u_usePattern=0 gives
// solid color.
void draw_markers() {
    if (!markers_present()) return;
    if (g_marker_opacity <= 0.0f) return;
    if (g_markers_dirty) {
        rebuild_marker_buffers();
        g_markers_dirty = false;
    }

    glUniform1f(g_loc_use_pattern, 0.0f);
    auto draw = [](GLuint vbo, GLenum mode, GLsizei count, float r, float g, float b, float a) {
        if (!vbo || count == 0) return;
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(g_loc_position);
        glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glUniform4f(g_loc_color, r, g, b, a * g_marker_opacity);
        glDrawArrays(mode, 0, count);
    };

    // Translucent fill (always on -- deliberately ignores g_show_infill).
    draw(g_marker_fill_vbo, GL_TRIANGLES, g_marker_fill_vertex_count, 1.0f, 0.1f, 0.1f, 0.18f);

    if (g_marker_outline_vbo && g_marker_outline_ebo && g_marker_outline_index_count > 0) {
        glBindBuffer(GL_ARRAY_BUFFER, g_marker_outline_vbo);
        glEnableVertexAttribArray(g_loc_position);
        glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glUniform4f(g_loc_color, 1.0f, 0.15f, 0.15f, 0.95f * g_marker_opacity);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_marker_outline_ebo);
        glDrawElements(GL_LINE_LOOP, g_marker_outline_index_count, GL_UNSIGNED_INT, 0);
    }

    draw(g_marker_edge_vbo, GL_LINES, g_marker_edge_vertex_count, 1.0f, 0.15f, 0.15f, 0.95f);
    if (!g_marker_visible_edges.empty() && g_zoom != g_marker_tick_zoom) build_marker_ticks();
    draw(g_marker_tick_vbo, GL_LINES, g_marker_tick_vertex_count, 1.0f, 0.15f, 0.15f, 0.95f);

    // Selected marker re-drawn on top in the theme's ink color -- the point is
    // maximum contrast against both the background and the red overlay.
    draw(g_marker_sel_vbo, GL_LINES, g_marker_sel_vertex_count, g_ink_color[0], g_ink_color[1],
         g_ink_color[2], 0.9f);
}

struct ViewRect {
    float min_x, max_x, min_y, max_y;
};

// World-space extent of the current viewport, derived from the same
// pan/zoom the vertex shader applies (see kVertexShaderSrc). Padded by a few
// pixels so a polygon is drawn slightly before it crosses into view, rather
// than appearing exactly at the edge.
// The world rectangle a `width` x `height` pixel render at the current camera
// covers. The canvas is the usual one; the layer cache is rendered over a
// larger extent than the canvas and has to cull against that instead.
ViewRect view_rect_for(int width, int height) {
    float half_w = (float)width * 0.5f / g_zoom + kViewPadPx;
    float half_h = (float)height * 0.5f / g_zoom + kViewPadPx;
    return {g_pan_x - half_w, g_pan_x + half_w, g_pan_y - half_h, g_pan_y + half_h};
}

ViewRect current_view_rect() { return view_rect_for(g_canvas_width, g_canvas_height); }

bool bbox_intersects_view(float min_x, float max_x, float min_y, float max_y, const ViewRect& view) {
    return min_x <= view.max_x && max_x >= view.min_x && min_y <= view.max_y && max_y >= view.min_y;
}

// Writes the per-frame "visible polygons" readout into #renderStats (a span
// inside #ui, see uploadLayers). layers_drawn/layers_total count only the
// layer-level visibility/bbox skip in draw_frame -- there's no per-polygon
// culling anymore, so every drawn layer's polygons are all visible.
void update_render_stats(uint64_t visible_polygons, int layers_drawn, int layers_total,
                         uint64_t draw_calls) {
    char buf[512];
    // Draw calls are the number to read first on a slow frame. Geometry costs
    // what it costs, but the calls are a choice: a layer draws in two, and
    // every GPU-instanced cell adds one per layer it touches (see
    // kInstanceThreshold). Tens of thousands here and the frame time is the
    // calls; a few hundred here and a slow frame is the geometry itself, which
    // is a different problem with a different fix.
    int len = snprintf(buf, sizeof(buf),
             "Visible: %llu / %llu polygons<br>Render: %llu draw calls (%d / %d layers on screen)",
             (unsigned long long)visible_polygons, (unsigned long long)g_total_polygons,
             (unsigned long long)draw_calls, layers_drawn, layers_total);
    if (g_total_labels > 0 && len > 0 && (size_t)len < sizeof(buf)) {
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "<br>Labels: %llu / %llu drawn",
                        (unsigned long long)(g_show_text ? g_labels_drawn : 0),
                        (unsigned long long)g_total_labels);
    }
    // GPU memory we asked the driver for, split into the part that scales with
    // the design (vertex/index/instance buffers) and the part that scales with
    // the window (merge mode's coverage mask) -- they grow for unrelated
    // reasons, so a single total hides which one is moving. Actual driver
    // usage is higher and unqueryable from WebGL; see g_gpu_buffer_bytes.
    if (len > 0 && (size_t)len < sizeof(buf)) {
        const double mb = 1024.0 * 1024.0;
        len += snprintf(buf + len, sizeof(buf) - (size_t)len,
                        "<br>GPU: %.1f MB (geom %.1f + mask %.1f + cache %.1f)",
                        (double)(g_gpu_buffer_bytes + g_mask_tex_bytes + g_cache_tex_bytes) / mb,
                        (double)g_gpu_buffer_bytes / mb, (double)g_mask_tex_bytes / mb,
                        (double)g_cache_tex_bytes / mb);
    }
    // Frame time is only measured across back-to-back frames (see
    // draw_frame); before any interaction there's nothing meaningful to show.
    if (g_frame_ms_ema > 0.0f && len > 0 && (size_t)len < sizeof(buf)) {
        snprintf(buf + len, sizeof(buf) - (size_t)len, "<br>Frame: %.1f ms (%.0f fps)", g_frame_ms_ema,
                 1000.0f / g_frame_ms_ema);
    }
    set_inner_html_trusted("renderStats", buf);
}

// Upper bound on labels drawn in one frame. Text is only legible a few
// hundred labels to a screen; past this the extra glyphs are unreadable
// overlap that costs both the rebuild below and the draw. Hit only when
// zoomed out over a label-dense design, where the text is mush either way.
constexpr uint64_t kMaxLabelsPerFrame = 4000;

// Extra world-space margin on the label cull test: a label's glyphs run right
// and up from its origin (or are centered on it) in *screen* space, so an
// origin just off-screen can still have visible text. 400px covers a ~40
// character label at kTextCapHeightPx.
constexpr float kTextCullPadPx = 400.0f;

// How much larger than the viewport the buffer is built, per side, as a
// fraction of the viewport. Half a screen in every direction is enough that
// a normal drag doesn't leave the built region mid-gesture.
constexpr float kTextBuildMargin = 0.5f;

// Refills g_text_vbo with the glyph segments of every label in (a margin
// around) the current view, grouped into one contiguous range per layer so
// each range can be drawn in that layer's frame color. Labels outside the
// region are skipped entirely, so the buffer stays small no matter how many
// labels the design holds.
void rebuild_text_buffer() {
    g_text_ranges.clear();
    g_labels_drawn = 0;
    std::vector<float> vertices;

    const ViewRect view = current_view_rect();
    const float margin_x = (view.max_x - view.min_x) * kTextBuildMargin;
    const float margin_y = (view.max_y - view.min_y) * kTextBuildMargin;
    const ViewRect region = {view.min_x - margin_x, view.max_x + margin_x, view.min_y - margin_y,
                             view.max_y + margin_y};
    // On top of the margin, the glyphs of a label whose origin sits just
    // outside the region can still reach into it -- they extend from the
    // origin in screen space, so that reach is a pixel distance.
    const float pad = kTextCullPadPx / g_zoom;

    for (size_t i = 0; i < g_layers.size(); i++) {
        const LayerBuffer& layer = g_layers[i];
        if (!layer.visible || layer.labels.empty()) continue;
        if (!bbox_intersects_view(layer.min_x, layer.max_x, layer.min_y, layer.max_y, region)) continue;

        GLint first = (GLint)(vertices.size() / 4);
        for (const TextLabel& label : layer.labels) {
            if (g_labels_drawn >= kMaxLabelsPerFrame) break;
            if (label.x < region.min_x - pad || label.x > region.max_x + pad) continue;
            if (label.y < region.min_y - pad || label.y > region.max_y + pad) continue;
            stroke_font::append_text_vertices(label.text, label.x, label.y, label.anchor, vertices);
            g_labels_drawn++;
        }
        GLsizei count = (GLsizei)(vertices.size() / 4) - first;
        if (count > 0) g_text_ranges.push_back({i, first, count});
        if (g_labels_drawn >= kMaxLabelsPerFrame) break;
    }

    if (!vertices.empty()) {
        if (!g_text_vbo) glGenBuffers(1, &g_text_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, g_text_vbo);
        buffer_data_tracked(GL_ARRAY_BUFFER, g_text_vbo, (GLsizeiptr)(vertices.size() * sizeof(float)),
                            vertices.data(), GL_DYNAMIC_DRAW);
    }
    g_text_dirty = false;
    g_text_built_min_x = region.min_x;
    g_text_built_max_x = region.max_x;
    g_text_built_min_y = region.min_y;
    g_text_built_max_y = region.max_y;
    g_text_built_zoom = g_zoom;
    g_text_built_capped = g_labels_drawn >= kMaxLabelsPerFrame;
}

// Draws the label overlay above the layer geometry (and below the markers and
// the ruler). Runs its own program -- the glyph vertices carry a pixel offset
// the layer shader knows nothing about -- and restores g_program afterwards,
// which is what the passes after it expect to still be bound.
void draw_text() {
    if (!g_show_text) return;
    const ViewRect view = current_view_rect();
    bool inside_built_region = view.min_x >= g_text_built_min_x && view.max_x <= g_text_built_max_x &&
                               view.min_y >= g_text_built_min_y && view.max_y <= g_text_built_max_y;
    // A capped build holds an arbitrary subset of a label-dense region, so the
    // labels it dropped have to be reconsidered whenever the zoom changes --
    // otherwise zooming in on an area whose labels lost the cap would show
    // nothing, since zooming in never leaves the built region.
    bool stale_cap = g_text_built_capped && g_zoom != g_text_built_zoom;
    if (g_text_dirty || !inside_built_region || stale_cap) {
        rebuild_text_buffer();
    }
    if (g_text_ranges.empty() || !g_text_vbo) return;

    glUseProgram(g_text_program);
    glUniform2f(g_text_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_text_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_text_loc_zoom, g_zoom);

    const GLsizei stride = 4 * (GLsizei)sizeof(float);
    glBindBuffer(GL_ARRAY_BUFFER, g_text_vbo);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, stride, (void*)0);
    glEnableVertexAttribArray(kAttrTextOffset);
    glVertexAttribPointer(kAttrTextOffset, 2, GL_FLOAT, GL_FALSE, stride, (void*)(2 * sizeof(float)));

    for (const TextRange& range : g_text_ranges) {
        const LayerBuffer& layer = g_layers[range.layer_index];
        // The layer's frame color, floored at a legible alpha -- a .lyp can
        // set a frame alpha low enough that 1px strokes all but disappear.
        glUniform4f(g_text_loc_color, layer.frame_color[0], layer.frame_color[1], layer.frame_color[2],
                    std::max(layer.frame_color[3], 0.9f));
        glDrawArrays(GL_LINES, range.first, range.count);
    }

    // a_offset is only ever fed by this pass; leaving the array enabled would
    // point the other programs' attribute 4 at a buffer they never bound.
    glDisableVertexAttribArray(kAttrTextOffset);
    glUseProgram(g_program);
}

// Appends a stroke from (x0,y0) to (x1,y1) of half-thickness t as two
// triangles (12 floats).
void append_stroke(std::vector<float>& out, float x0, float y0, float x1, float y1, float t) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0.0f) return;
    float nx = -dy / len * t, ny = dx / len * t;
    const float v[12] = {x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny,
                         x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny};
    out.insert(out.end(), v, v + 12);
}

// The port overlay: above the text, below the markers (a violation on a port
// is the thing to see) -- see the state block by g_ports for what is drawn.
void draw_ports() {
    g_ports_drawn = 0;
    g_port_names_drawn = 0;
    g_nested_ports_hidden = false;
    if (!g_show_ports || !ports_present()) return;

    const float px = 1.0f / g_zoom;
    const float stroke = kPortStrokePx * px;
    const float min_bar = kPortMinBarPx * px;
    const float arrow_px = kPortArrowPx * px;
    const float head = kPortHeadPx * px;
    // Everything a port draws stays within (its width + the arrow) of its
    // position, so a view padded by that much is what decides what's culled.
    // The label reaches further, but a name for a port just off screen is
    // acceptable to lose.
    float max_reach = arrow_px + head;
    for (const WorldPort& p : g_ports) max_reach = std::max(max_reach, p.width);
    float half_w = (float)g_canvas_width * 0.5f * px + max_reach;
    float half_h = (float)g_canvas_height * 0.5f * px + max_reach;
    const ViewRect view = {g_pan_x - half_w, g_pan_x + half_w, g_pan_y - half_h, g_pan_y + half_h};

    // Vertices per type, so each type is one draw in its own color.
    std::vector<std::vector<float>> verts(g_port_type_colors.size());
    std::vector<std::vector<float>> text(g_port_type_colors.size());
    size_t total_verts = 0;
    auto in_view = [&](const WorldPort& p) {
        return p.x >= view.min_x && p.x <= view.max_x && p.y >= view.min_y && p.y <= view.max_y;
    };

    // Zoomed out, the first kMaxNestedPortsInView + 1 placed ports are nearly
    // all in view, so this count stops early exactly when it would be long.
    size_t top_count = std::min(g_port_top_count, g_ports.size());
    size_t nested_in_view = 0;
    for (size_t i = top_count; i < g_ports.size() && nested_in_view <= kMaxNestedPortsInView; i++) {
        if (in_view(g_ports[i])) nested_in_view++;
    }
    g_nested_ports_hidden = nested_in_view > kMaxNestedPortsInView;
    size_t end = g_nested_ports_hidden ? top_count : g_ports.size();

    for (size_t i = 0; i < end; i++) {
        const WorldPort& p = g_ports[i];
        if (!in_view(p)) continue;
        if (total_verts >= kMaxPortVertsPerFrame) break;
        uint32_t type = p.type < verts.size() ? p.type : 0;
        std::vector<float>& out = verts[type];

        // The bar across the port, its true width where that is large enough
        // to see and a fixed few pixels otherwise.
        float bar = std::max(p.width, min_bar);
        float perp_x = -p.dy, perp_y = p.dx;
        append_stroke(out, p.x - perp_x * bar * 0.5f, p.y - perp_y * bar * 0.5f,
                      p.x + perp_x * bar * 0.5f, p.y + perp_y * bar * 0.5f, stroke);

        // The arrow out of the port along the direction it faces.
        float len = std::max(p.width * 0.75f, arrow_px);
        float tip_x = p.x + p.dx * len, tip_y = p.y + p.dy * len;
        float h = std::min(head, len * 0.5f);
        append_stroke(out, p.x, p.y, tip_x - p.dx * h * 0.6f, tip_y - p.dy * h * 0.6f, stroke);
        float base_x = tip_x - p.dx * h, base_y = tip_y - p.dy * h;
        const float tri[6] = {tip_x, tip_y, base_x + perp_x * h * 0.5f, base_y + perp_y * h * 0.5f,
                              base_x - perp_x * h * 0.5f, base_y - perp_y * h * 0.5f};
        out.insert(out.end(), tri, tri + 6);
        total_verts += 30;
        g_ports_drawn++;

        // The name, just past the arrow's tip, centered on the direction line.
        // Horizontal at a fixed size like every label the viewer draws.
        if (g_port_names_drawn < kMaxPortNamesPerFrame) {
            std::string name = port_name(i);
            if (!name.empty()) {
                float gap = kPortLabelGapPx * px;
                // Push the anchor out by half the text's own extent along the
                // direction so the glyphs clear the arrow head from any angle:
                // cap height vertically, roughly 0.6 cap heights per character
                // horizontally.
                float half_text_w = 0.3f * stroke_font::kTextCapHeightPx * (float)name.size() * px;
                float half_text_h = 0.5f * stroke_font::kTextCapHeightPx * px;
                float shift = gap + std::fabs(p.dx) * half_text_w + std::fabs(p.dy) * half_text_h;
                float lx = tip_x + p.dx * shift, ly = tip_y + p.dy * shift;
                // Anchor 5 = horizontally centered, vertically middle.
                stroke_font::append_text_vertices(name, lx, ly, 5, text[type]);
                g_port_names_drawn++;
            }
        }
    }
    if (g_ports_drawn == 0) return;

    // Bars, shafts and heads with the layer program (camera uniforms already
    // set for this frame), one color per type.
    glUniform1f(g_loc_use_pattern, 0.0f);
    for (size_t t = 0; t < verts.size(); t++) {
        if (verts[t].empty()) continue;
        if (!g_port_vbo) glGenBuffers(1, &g_port_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, g_port_vbo);
        buffer_data_tracked(GL_ARRAY_BUFFER, g_port_vbo, (GLsizeiptr)(verts[t].size() * sizeof(float)),
                            verts[t].data(), GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(g_loc_position);
        glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
        const std::array<float, 3>& c = g_port_type_colors[t];
        glUniform4f(g_loc_color, c[0], c[1], c[2], 0.95f);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(verts[t].size() / 2));
    }

    // Names with the text program, as draw_text does it.
    bool any_text = false;
    for (const auto& t : text) any_text = any_text || !t.empty();
    if (!any_text) return;
    glUseProgram(g_text_program);
    glUniform2f(g_text_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_text_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_text_loc_zoom, g_zoom);
    const GLsizei stride = 4 * (GLsizei)sizeof(float);
    if (!g_port_text_vbo) glGenBuffers(1, &g_port_text_vbo);
    for (size_t t = 0; t < text.size(); t++) {
        if (text[t].empty()) continue;
        glBindBuffer(GL_ARRAY_BUFFER, g_port_text_vbo);
        buffer_data_tracked(GL_ARRAY_BUFFER, g_port_text_vbo, (GLsizeiptr)(text[t].size() * sizeof(float)),
                            text[t].data(), GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(g_loc_position);
        glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, stride, (void*)0);
        glEnableVertexAttribArray(kAttrTextOffset);
        glVertexAttribPointer(kAttrTextOffset, 2, GL_FLOAT, GL_FALSE, stride, (void*)(2 * sizeof(float)));
        const std::array<float, 3>& c = g_port_type_colors[t];
        glUniform4f(g_text_loc_color, c[0], c[1], c[2], 0.95f);
        glDrawArrays(GL_LINES, 0, (GLsizei)(text[t].size() / 4));
    }
    glDisableVertexAttribArray(kAttrTextOffset);
    glUseProgram(g_program);
}

float clamp_zoom_value(float zoom) {
    float min_zoom = g_fit_zoom * kMinZoomRatio;
    // max() rather than the constant alone: a design small enough that framing
    // it already needs more than kMaxZoomPxPerUm (a handful of nm across, or a
    // point marker's degenerate box) still has to be able to reach its own fit
    // zoom, or zoom-to-fit would be clamped away from actually fitting.
    float max_zoom = std::max(kMaxZoomPxPerUm, g_fit_zoom);
    return std::clamp(zoom, min_zoom, max_zoom);
}

// Keeps the design bbox from being panned entirely out of view: pan is
// clamped so the current viewport (half_w/half_h around it, same math as
// current_view_rect) always overlaps the bbox by at least a hair, rather
// than letting the user scroll off into empty space indefinitely.
void clamp_pan() {
    if (g_bbox_min_x > g_bbox_max_x) return;
    float half_w = (float)g_canvas_width * 0.5f / g_zoom;
    float half_h = (float)g_canvas_height * 0.5f / g_zoom;
    g_pan_x = std::clamp(g_pan_x, g_bbox_min_x - half_w, g_bbox_max_x + half_w);
    g_pan_y = std::clamp(g_pan_y, g_bbox_min_y - half_h, g_bbox_max_y + half_h);
}

// Points the three per-instance affine attributes at an InstancedBatch's
// instance VBO with a per-instance divisor. Called once per batch at upload
// time, from make_vao, which is what records it -- never per frame.
void enable_instance_attribs(GLuint instance_vbo) {
    const GLsizei stride = kInstanceStrideFloats * (GLsizei)sizeof(float);
    glBindBuffer(GL_ARRAY_BUFFER, instance_vbo);
    glEnableVertexAttribArray(g_loc_i_col0);
    glVertexAttribPointer(g_loc_i_col0, 2, GL_FLOAT, GL_FALSE, stride, (void*)0);
    glVertexAttribDivisor(g_loc_i_col0, 1);
    glEnableVertexAttribArray(g_loc_i_col1);
    glVertexAttribPointer(g_loc_i_col1, 2, GL_FLOAT, GL_FALSE, stride, (void*)(2 * sizeof(float)));
    glVertexAttribDivisor(g_loc_i_col1, 1);
    glEnableVertexAttribArray(g_loc_i_translate);
    glVertexAttribPointer(g_loc_i_translate, 2, GL_FLOAT, GL_FALSE, stride, (void*)(4 * sizeof(float)));
    glVertexAttribDivisor(g_loc_i_translate, 1);
}


// Bakes one draw's whole attribute setup into a vertex array object, once, at
// upload time -- position from position_vbo, the per-instance affine from
// instance_vbo when there is one, and the element buffer, since the
// ELEMENT_ARRAY binding is VAO state (the ARRAY binding is not; it is captured
// by glVertexAttribPointer instead).
//
// This is the difference between ~20 WebGL calls per batch per frame and two.
// Every program here binds the same attribute indices explicitly at link time
// (see link_program), so one VAO is valid under all of them -- the normal
// layer program, merge mode's mask program and the pick program alike.
GLuint make_vao(GLuint position_vbo, GLuint ebo, GLuint instance_vbo) {
    if (!position_vbo) return 0;
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, position_vbo);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
    if (instance_vbo) enable_instance_attribs(instance_vbo);
    if (ebo) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    // Back to the shared one, which every draw that isn't a layer still uses
    // and which leaves the instance attributes disabled at their generic
    // identity values (see init_gl).
    glBindVertexArray(g_vao);
    return vao;
}

// ---- Pick pass --------------------------------------------------------------
// See the g_pick_* declarations above for why this exists at all: the geometry
// is gone from the CPU after upload, so anything that needs to know what is at
// a point on screen asks the rasterizer.

// ---- Ruler snapping ---------------------------------------------------------
// What a snap candidate is. A vertex anywhere in range beats any edge: a corner
// is a more specific answer than the line leading to it, and it's what people
// aim at when they measure between shapes.
constexpr uint32_t kPickKindEdge = 1u;
constexpr uint32_t kPickKindVertex = 2u;

// How far the ruler reaches for something to snap to. Wider than the identify
// radius: you point *at* a layer, but you aim *near* a corner.
constexpr float kSnapRadiusPx = 12.0f;

// Draws one layer's outline geometry, static and instanced, under whatever
// program is bound -- as GL_LINES through the edge index buffer, or as
// GL_POINTS over the raw vertices.
void draw_layer_outline(const LayerBuffer& layer, GLenum primitive) {
    // The outline VAO serves both primitives: the element buffer it carries is
    // simply unused by the GL_POINTS draw, which walks the vertices instead.
    auto draw = [&](GLuint vao, GLsizei index_count, GLsizei vertex_count, GLsizei instances) {
        if (!vao) return;
        if (primitive == GL_POINTS ? vertex_count == 0 : index_count == 0) return;
        glBindVertexArray(vao);
        if (primitive == GL_POINTS) {
            if (instances > 0) glDrawArraysInstanced(GL_POINTS, 0, vertex_count, instances);
            else glDrawArrays(GL_POINTS, 0, vertex_count);
            return;
        }
        if (instances > 0) {
            glDrawElementsInstanced(GL_LINES, index_count, GL_UNSIGNED_INT, 0, instances);
        } else {
            glDrawElements(GL_LINES, index_count, GL_UNSIGNED_INT, 0);
        }
    };

    draw(layer.outline_vao, layer.outline_index_count, layer.outline_vertex_count, 0);
    for (const InstancedBatch& batch : layer.instanced_batches) {
        draw(batch.outline_vao, batch.outline_index_count, batch.outline_vertex_count,
             batch.instance_count);
    }
    glBindVertexArray(g_vao);
}

// Whether g_pick_buffer still shows what the canvas would: drawn at this
// size, under this camera, over this geometry and visibility (g_layer_epoch
// moves with both, as it does for the frame cache).
bool pick_cache_fresh() {
    return g_pick_filled && g_pick_tex_width == g_canvas_width && g_pick_tex_height == g_canvas_height &&
           g_pick_zoom == g_zoom && g_pick_pan_x == g_pan_x && g_pick_pan_y == g_pan_y &&
           g_pick_epoch == g_layer_epoch;
}

// Draws every visible layer's outlines into the canvas-sized pick target under
// the current camera and reads the result into g_pick_buffer. False when there
// is nothing to pick against, or no target to pick with.
bool fill_pick_cache() {
    if (!g_gl_ready || !g_pick_fbo || g_layers.empty()) return false;
    const size_t texels = (size_t)g_canvas_width * (size_t)g_canvas_height;
    if (g_pick_tex_width != g_canvas_width || g_pick_tex_height != g_canvas_height) {
        glBindTexture(GL_TEXTURE_2D, g_pick_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, g_canvas_width, g_canvas_height, 0, GL_RGBA_INTEGER,
                     GL_UNSIGNED_INT, nullptr);
        g_pick_tex_width = g_canvas_width;
        g_pick_tex_height = g_canvas_height;
    }
    g_pick_buffer.resize(texels * 4);

    glBindFramebuffer(GL_FRAMEBUFFER, g_pick_fbo);
    glViewport(0, 0, g_canvas_width, g_canvas_height);
    // Integer color attachments cannot be blended -- drawing to one with
    // blending enabled is an error, not a silently ignored setting.
    glDisable(GL_BLEND);
    const GLuint zero[4] = {0u, 0u, 0u, 0u};
    glClearBufferuiv(GL_COLOR, 0, zero);
    glBindVertexArray(g_vao);
    glUseProgram(g_pick_program);
    glUniform2f(g_pick_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_pick_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_pick_loc_zoom, g_zoom);

    // Two passes over the layers rather than one interleaved pass, so a vertex
    // on an early layer can't be overwritten by an edge on a later one landing
    // in the same texel.
    const ViewRect view = current_view_rect();
    for (GLenum primitive : {GL_LINES, GL_POINTS}) {
        glUniform1ui(g_pick_loc_id, primitive == GL_POINTS ? kPickKindVertex : kPickKindEdge);
        for (const LayerBuffer& layer : g_layers) {
            if (!layer.visible) continue;
            if (!bbox_intersects_view(layer.min_x, layer.max_x, layer.min_y, layer.max_y, view)) continue;
            draw_layer_outline(layer, primitive);
        }
    }
    glReadPixels(0, 0, g_canvas_width, g_canvas_height, GL_RGBA_INTEGER, GL_UNSIGNED_INT,
                 g_pick_buffer.data());
    // The canvas itself is untouched -- nothing was drawn to it -- so no redraw
    // is owed afterwards.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_canvas_width, g_canvas_height);
    glEnable(GL_BLEND);
    glUseProgram(g_program);

    g_pick_filled = true;
    g_pick_zoom = g_zoom;
    g_pick_pan_x = g_pan_x;
    g_pick_pan_y = g_pan_y;
    g_pick_epoch = g_layer_epoch;
    return true;
}

// Measure mode is over, so the canvas-sized readback is dead weight until it
// starts again -- 16 bytes a canvas pixel on the wasm heap.
void release_pick_cache() {
    g_pick_filled = false;
    std::vector<uint32_t>().swap(g_pick_buffer);
}

// Nearest snappable point to a screen position, in world coordinates. False
// means nothing within kSnapRadiusPx and the caller should use the bare cursor
// position.
//
// What comes back is exact, not quantized to the pixel that found it: the pick
// fragment shader carries each fragment's world position through as raw bits,
// and for a GL_POINTS draw that varying is constant across the point, so a hit
// texel holds the vertex's own coordinates -- the same float32 the VBO holds,
// which is as exact as anything in this renderer gets. For GL_LINES it
// interpolates to a point that lies on the segment. That is the whole reason
// snapping can work with no CPU-side geometry at all: the answer doesn't have
// to be found in a data structure, only rendered.
bool pick_snap_at(float screen_x, float screen_y, float& out_x, float& out_y) {
    if (!pick_cache_fresh() && !fill_pick_cache()) return false;

    // Texel (i, j) covers canvas pixel column i and, rows being bottom-up,
    // screen row height - 1 - j; its centre is what the distance is measured
    // to, the same way the old per-move window measured from its centre.
    const int width = g_pick_tex_width;
    const int height = g_pick_tex_height;
    const int reach = (int)std::ceil(kSnapRadiusPx);
    const int ci = (int)std::floor(screen_x);
    const int cj = height - 1 - (int)std::floor(screen_y);
    int best_index = -1;
    uint32_t best_kind = 0;
    float best_dist2 = HUGE_VALF;
    const float radius2 = kSnapRadiusPx * kSnapRadiusPx;
    for (int j = std::max(0, cj - reach); j <= std::min(height - 1, cj + reach); j++) {
        const float dy = ((float)height - ((float)j + 0.5f)) - screen_y;
        for (int i = std::max(0, ci - reach); i <= std::min(width - 1, ci + reach); i++) {
            const size_t at = ((size_t)j * (size_t)width + (size_t)i) * 4;
            if (g_pick_buffer[at + 3] == 0u) continue;
            const float dx = ((float)i + 0.5f) - screen_x;
            const float dist2 = dx * dx + dy * dy;
            if (dist2 > radius2) continue;
            const uint32_t kind = g_pick_buffer[at];
            if (!(kind > best_kind || (kind == best_kind && dist2 < best_dist2))) continue;
            best_kind = kind;
            best_dist2 = dist2;
            best_index = (int)at;
        }
    }
    if (best_index < 0) return false;
    std::memcpy(&out_x, &g_pick_buffer[(size_t)best_index + 1], sizeof(float));
    std::memcpy(&out_y, &g_pick_buffer[(size_t)best_index + 2], sizeof(float));
    return std::isfinite(out_x) && std::isfinite(out_y);
}

// Shift's constraint: hold the ruler to horizontal or vertical, whichever axis
// it already runs further along. Orthogonal only -- a layout's own geometry is
// what 45-degree measurements should come from, and snapping already provides
// those exactly.
void constrain_orthogonal(float x0, float y0, float& x1, float& y1) {
    if (std::fabs(x1 - x0) >= std::fabs(y1 - y0)) y1 = y0;
    else x1 = x0;
}

// Where a measure click or a moving ruler end actually lands, and whether that
// was a snap (which is what draws the indicator). Shift and snapping are
// deliberately exclusive: Shift asks for an exact axis, and a snap would pull
// the point straight back off it. Alt suspends snapping for the cases where the
// point wanted isn't on any geometry at all. Shift needs a first point to
// constrain against, hence `from_start`.
void resolve_measure_point(const EmscriptenMouseEvent* e, bool from_start, float& out_x, float& out_y) {
    if (e->shiftKey && from_start) {
        screen_to_world((float)e->targetX, (float)e->targetY, out_x, out_y);
        constrain_orthogonal(g_measure_x0, g_measure_y0, out_x, out_y);
        g_snap_active = false;
        return;
    }
    if (!e->altKey && pick_snap_at((float)e->targetX, (float)e->targetY, out_x, out_y)) {
        g_snap_active = true;
        g_snap_x = out_x;
        g_snap_y = out_y;
        return;
    }
    screen_to_world((float)e->targetX, (float)e->targetY, out_x, out_y);
    g_snap_active = false;
}

// Draws the background grid: one fullscreen triangle, no geometry, called
// straight after the clear so everything else lands on top of it.
//
// This is where the level of detail is chosen. The two decade pitches the
// shader draws are picked from the zoom alone: the finer one is the largest
// power of ten whose on-screen pitch is still at or under kGridTargetPx, and
// the coarser is ten times that. Since world units are microns (see
// update_scale_bar), those pitches are always round nm/µm/mm values that agree
// with the scale bar rather than arbitrary fractions of the viewport.
//
// The finer level's alpha ramps with its own on-screen pitch, not with the
// decade fraction, which is what makes zooming continuous: as the zoom passes a
// decade boundary the pitch each level is drawn at changes by a hair, so its
// alpha changes by a hair too -- see kGridFragmentShaderSrc for why the pair
// can be re-indexed mid-fade without anything visibly jumping. The pan offset
// is reduced modulo each pitch here, in double precision, because the shader
// cannot do it in float without tearing on a full-chip pan.
void draw_grid() {
    if (!g_show_grid || g_zoom <= 0.0f || !std::isfinite(g_zoom)) return;

    const double zoom = (double)g_zoom;
    // Underflow guard: a pitch that rounds to zero (absurd zoom, or a design
    // whose units make the fit zoom enormous) would divide by zero in the
    // shader and fill the screen -- grid_fine_spacing returns 0 for those.
    const double fine = grid_fine_spacing();
    if (!(fine > 0.0)) return;
    const double spacing[2] = {fine, fine * 10.0};

    float spacing_f[2];
    float pan_mod[4];
    float level_alpha[2];
    for (int i = 0; i < 2; i++) {
        spacing_f[i] = (float)spacing[i];
        pan_mod[i * 2] = (float)std::fmod((double)g_pan_x, spacing[i]);
        pan_mod[i * 2 + 1] = (float)std::fmod((double)g_pan_y, spacing[i]);
        // smoothstep(kGridFadeMinPx, kGridFadeFullPx, pitch in px)
        double t = (spacing[i] * zoom - (double)kGridFadeMinPx) /
                   ((double)kGridFadeFullPx - (double)kGridFadeMinPx);
        t = std::min(1.0, std::max(0.0, t));
        level_alpha[i] = (float)(t * t * (3.0 - 2.0 * t));
    }
    if (level_alpha[0] <= 0.0f && level_alpha[1] <= 0.0f) return;

    glUseProgram(g_grid_program);
    glUniform2f(g_grid_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform1f(g_grid_loc_zoom, g_zoom);
    glUniform2fv(g_grid_loc_pan_mod, 2, pan_mod);
    glUniform1fv(g_grid_loc_spacing, 2, spacing_f);
    glUniform1fv(g_grid_loc_level_alpha, 2, level_alpha);
    glUniform4f(g_grid_loc_color, g_ink_color[0], g_ink_color[1], g_ink_color[2],
                g_light_theme ? kGridAlphaLight : kGridAlphaDark);
    glUniform1f(g_grid_loc_half_width, kGridHalfWidthPx);
    // The fullscreen triangle comes from gl_VertexID, so a_position must not be
    // left enabled as an array (same rule as the merge composite pass below).
    // The previous frame's layer draws leave it enabled and pointing at a layer
    // VBO, and uploadLayers deletes those buffers -- deleting a buffer clears it
    // from the bound VAO's attribute bindings, so the first frame after a reload
    // would reach this draw with an enabled array and no buffer behind it. That
    // is an INVALID_OPERATION and the draw is dropped, i.e. the grid vanishes
    // until something else forces a redraw. The layer paths re-enable and
    // re-point it before each of their own draws, so turning it off here costs
    // them nothing.
    glDisableVertexAttribArray(g_loc_position);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

// Merge-mode path for one layer, two passes. Pass 1 rasterizes the layer's
// fill triangles (static + instanced, same VBOs the normal path draws) into
// the screen-sized R8 mask with blending off, collapsing any overlap into
// plain coverage -- the union of the layer's polygons, computed by the
// rasterizer instead of CPU polygon booleans. Pass 2 draws one fullscreen
// triangle that turns that mask into pixels: frame color along the coverage
// boundary, pattern fill inside, discard outside (see
// kCompositeFragmentShaderSrc). Alpha blending on the canvas is per-pass-2-
// fragment, so merged layers stack against other layers exactly like normal
// ones. Coverage comes from the triangulated fill data, so polygons that
// exceeded kMaxTriangulatePoints (rendered outline-only in normal mode)
// don't contribute here.
// A layer color as this slot should draw it: faded by the slot's crossfade
// opacity, and nudged toward the slot's hue when tinting is on.
//
// Folded into the color rather than added as a shader uniform because every
// path that draws geometry already uploads a vec4 color per layer -- the
// normal fill and outline draws, their instanced counterparts, and merge
// mode's composite pass. Scaling the alpha component here reaches all six
// call sites with no new uniform, no new shader variant, and no chance of one
// path silently missing the fade.
std::array<float, 4> slot_color(const LayerBuffer& layer, const std::array<float, 4>& base) {
    std::array<float, 4> out = base;
    out[3] = base[3] * g_slot_alpha[layer.source];
    if (g_slot_tint) {
        for (int i = 0; i < 3; i++) {
            out[i] = base[i] + (kSlotTint[layer.source][i] - base[i]) * kSlotTintMix;
        }
    }
    return out;
}

// True when a layer entry has anything at all to rasterize.
bool layer_has_geometry(const LayerBuffer& layer) {
    if (layer.fill_ebo != 0 || layer.outline_ebo != 0) return true;
    for (const InstancedBatch& batch : layer.instanced_batches) {
        if (batch.fill_ebo || batch.outline_ebo) return true;
    }
    return false;
}

// Rasterizes one layer entry's coverage into whatever framebuffer, program,
// viewport and camera uniforms the caller has already set up. Shared by merge
// mode (which unions a layer with itself) and the difference highlight (which
// puts two layouts' copies of one layer into two channels of the same mask),
// so the two always agree about what "covered" means.
//
// Deliberately draws boundaries as well as fill, and deliberately ignores the
// Infill toggle. A 0.5um waveguide on a full-chip view is a few hundredths of
// a pixel wide: it covers no sample, contributes nothing, and the layer
// disappears exactly where it is densest. Lines have a one-fragment minimum
// width, so drawing each polygon's boundary guarantees every shape leaves
// coverage behind however thin it has become on screen. Safe to do
// unconditionally -- coverage is a union, so boundaries interior to it change
// nothing, and the outer edge gains at most half a mask texel (a quarter of a
// canvas pixel at the default scale). It also picks up the polygons too large
// to triangulate, which used to be missing from merged layers altogether.
// Leaves a layer VAO bound: both callers finish with a fullscreen pass that
// needs the shared one, and rebind it themselves.
void draw_layer_coverage(const LayerBuffer& layer) {
    if (layer.fill_vao) {
        glBindVertexArray(layer.fill_vao);
        glDrawElements(GL_TRIANGLES, layer.fill_index_count, GL_UNSIGNED_INT, 0);
    }
    if (layer.outline_vao && layer.outline_index_count) {
        glBindVertexArray(layer.outline_vao);
        glDrawElements(GL_LINES, layer.outline_index_count, GL_UNSIGNED_INT, 0);
    }
    for (const InstancedBatch& batch : layer.instanced_batches) {
        if (batch.fill_vao) {
            glBindVertexArray(batch.fill_vao);
            glDrawElementsInstanced(GL_TRIANGLES, batch.fill_index_count, GL_UNSIGNED_INT, 0, batch.instance_count);
        }
        if (batch.outline_vao && batch.outline_index_count) {
            glBindVertexArray(batch.outline_vao);
            glDrawElementsInstanced(GL_LINES, batch.outline_index_count, GL_UNSIGNED_INT, 0,
                                    batch.instance_count);
        }
    }
}

void draw_layer_merged(const LayerBuffer& layer) {
    if (!layer_has_geometry(layer)) return;

    // Pass 1: coverage mask, rasterized at g_mask_scale times the canvas
    // resolution for anti-aliasing (see kCompositeFragmentShaderSrc). Only
    // the viewport changes -- the camera uniforms produce clip-space
    // coordinates, which are viewport-independent, so the same values place
    // every vertex at exactly scale x its canvas pixel position.
    glBindFramebuffer(GL_FRAMEBUFFER, g_mask_fbo);
    glViewport(0, 0, g_canvas_width * g_mask_scale, g_canvas_height * g_mask_scale);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g_mask_program);
    glUniform2f(g_mask_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_mask_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_mask_loc_zoom, g_zoom);
    draw_layer_coverage(layer);

    // Pass 2: composite boundary + fill onto the canvas, back at 1:1.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_canvas_width, g_canvas_height);
    glEnable(GL_BLEND);
    glUseProgram(g_comp_program);
    glUniform1i(g_comp_loc_mask_scale, g_mask_scale);
    const std::array<float, 4> comp_fill = solid_fill_color(slot_color(layer, layer.fill_color));
    const std::array<float, 4> comp_frame = slot_color(layer, layer.frame_color);
    glUniform4fv(g_comp_loc_fill_color, 1, comp_fill.data());
    glUniform4fv(g_comp_loc_frame_color, 1, comp_frame.data());
    const fill_patterns::Pattern& pattern = pattern_of(layer);
    glUniform1f(g_comp_loc_use_pattern, g_solid_fill ? 0.0f : 1.0f);
    glUniform1i(g_comp_loc_pattern_layer, layer.pattern);
    glUniform2i(g_comp_loc_pattern_size, pattern.width, pattern.height);
    glUniform1i(g_comp_loc_pattern_shift, layer.pattern_shift);
    glUniform2i(g_comp_loc_pattern_phase, kPatternPhase, kPatternPhase);
    glUniform1f(g_comp_loc_show_fill, g_show_infill ? 1.0f : 0.0f);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_mask_tex);
    // The fullscreen triangle comes from gl_VertexID; a_position must not be
    // an enabled array here or GL would read (and bounds-check) whatever
    // buffer the mask pass left bound. Back on the shared VAO first, so the
    // disable lands there rather than in a layer's baked setup.
    glBindVertexArray(g_vao);
    glDisableVertexAttribArray(g_loc_position);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glUseProgram(g_program);
}

// Paints, over the drawn scene, where the two loaded layouts disagree: one
// colour for geometry the first has and the second does not, another for the
// reverse.
//
// Per (layer, datatype), not over the two layouts' silhouettes, which is what
// an offline XOR does and the only definition that answers the question being
// asked -- a shape that moved from one layer to another is a removal on one
// and an addition on the other, not a non-event because the ink stayed put.
//
// The cost is one mask clear plus one fullscreen composite per layer pair,
// which is exactly the shape and scale of merge mode's per-layer cost, on a
// mask allocated whether this is on or not. Both layouts rasterize through
// the same camera into the same texture in the same frame, which is why the
// comparison is meaningful at all: it is only possible because the two
// layouts share one GL context, which is the thing two synced viewers could
// never offer.
void draw_diff_highlight() {
    if (!g_diff_highlight || !g_mask_fbo || g_canvas_width <= 0 || g_canvas_height <= 0) return;

    struct DiffPair {
        const LayerBuffer* side[kSlotCount] = {nullptr, nullptr};
    };
    std::unordered_map<uint64_t, DiffPair> pairs;
    pairs.reserve(g_layers.size());
    for (const LayerBuffer& layer : g_layers) {
        if (!layer.visible || !layer_has_geometry(layer)) continue;
        pairs[layer.tag()].side[layer.source] = &layer;
    }
    if (pairs.empty()) return;

    const ViewRect view = current_view_rect();
    bool drew = false;

    for (const auto& entry : pairs) {
        const DiffPair& pair = entry.second;

        // Cull on the union of the two sides' extents: a layer only one of
        // them has still has to be checked against the view, and it has only
        // one extent to check.
        float min_x = HUGE_VALF, max_x = -HUGE_VALF, min_y = HUGE_VALF, max_y = -HUGE_VALF;
        for (int i = 0; i < kSlotCount; i++) {
            if (!pair.side[i]) continue;
            min_x = std::min(min_x, pair.side[i]->min_x);
            max_x = std::max(max_x, pair.side[i]->max_x);
            min_y = std::min(min_y, pair.side[i]->min_y);
            max_y = std::max(max_y, pair.side[i]->max_y);
        }
        if (!bbox_intersects_view(min_x, max_x, min_y, max_y, view)) continue;

        // Pass 1: both layouts' coverage for this layer into one mask, the
        // first in red and the second in green. One clear covers both, since
        // each pass only writes its own channel.
        glBindFramebuffer(GL_FRAMEBUFFER, g_mask_fbo);
        glViewport(0, 0, g_canvas_width * g_mask_scale, g_canvas_height * g_mask_scale);
        glDisable(GL_BLEND);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(g_mask_program);
        glUniform2f(g_mask_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
        glUniform2f(g_mask_loc_offset, g_pan_x, g_pan_y);
        glUniform1f(g_mask_loc_zoom, g_zoom);
        for (int i = 0; i < kSlotCount; i++) {
            if (!pair.side[i]) continue;
            glColorMask(i == 0, i == 1, GL_FALSE, GL_FALSE);
            draw_layer_coverage(*pair.side[i]);
        }
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        // Pass 2: paint the disagreement, back at 1:1.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, g_canvas_width, g_canvas_height);
        glEnable(GL_BLEND);
        glUseProgram(g_diff_program);
        glUniform1i(g_diff_loc_mask_scale, g_mask_scale);
        glUniform4fv(g_diff_loc_color_a, 1, kDiffColorA);
        glUniform4fv(g_diff_loc_color_b, 1, kDiffColorB);
        glUniform1f(g_diff_loc_threshold, kDiffThreshold);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_mask_tex);
        // Same reason as the merge composite: the fullscreen triangle comes
        // from gl_VertexID, so a_position must not be an enabled array here,
        // and the shared VAO is the one it may be disabled in.
        glBindVertexArray(g_vao);
        glDisableVertexAttribArray(g_loc_position);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        drew = true;
    }

    if (drew) glUseProgram(g_program);
}

// The pixel metrics every highlight outline is built from, converted to world
// units at the current zoom, and the viewport the dashes are clipped to.
//
// Clipping to the view is what bounds the work: zoomed into one corner of a
// die-sized cell, a side is millions of pixels long, and every dash but the
// handful on screen would be built only to fall outside the viewport. Clipped,
// the dashes along one side can't outnumber the canvas's own size in dashes --
// and a selection's boxes that are off screen entirely (the other 39 copies of
// a cell, while you look at one) cost four comparisons.
//
// The rect is computed here rather than taken from current_view_rect() because
// that one pads by a *world* distance (a fixed pixel count divided by zoom), which
// at a high zoom is an arbitrarily large number of pixels -- and it's precisely
// a pixel-sized viewport that bounds the dash count. Two dash periods of pad
// keeps a dash straddling the edge from popping.
struct HighlightPen {
    float t, dash, period, min_world;
    ViewRect view;
};

HighlightPen highlight_pen() {
    HighlightPen pen;
    pen.t = kHighlightRingPx / g_zoom;  // half-thickness
    pen.dash = kHighlightDashPx / g_zoom;
    pen.period = (kHighlightDashPx + kHighlightGapPx) / g_zoom;
    pen.min_world = kHighlightMinPx / g_zoom;
    float half_w = (float)g_canvas_width * 0.5f / g_zoom + 2.0f * pen.period;
    float half_h = (float)g_canvas_height * 0.5f / g_zoom + 2.0f * pen.period;
    pen.view = {g_pan_x - half_w, g_pan_x + half_w, g_pan_y - half_h, g_pan_y + half_h};
    return pen;
}

void append_quad(std::vector<float>& verts, float x0, float y0, float x1, float y1) {
    const float v[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
    verts.insert(verts.end(), v, v + 12);
}

// One axis-aligned side of a box, as dashes along [lo, hi] of one axis. The
// dash grid is anchored at `lo` -- the side's true start, not the clipped one
// -- so panning moves the dashes with the geometry instead of sliding them
// along the edge.
void append_dashed_side(std::vector<float>& verts, const HighlightPen& pen, bool horizontal, float lo, float hi,
                        float a, float b) {
    const ViewRect& view = pen.view;
    // Wholly off-screen across its short axis: nothing to walk at all.
    if (horizontal) {
        if (b < view.min_y || a > view.max_y) return;
    } else {
        if (b < view.min_x || a > view.max_x) return;
    }
    float clip_lo = std::max(lo, horizontal ? view.min_x : view.min_y);
    float clip_hi = std::min(hi, horizontal ? view.max_x : view.max_y);
    if (clip_hi <= clip_lo) return;
    // Dashes are laid on a fixed grid from `lo`; start at the last one that
    // can still reach clip_lo.
    double first = std::floor((double)(clip_lo - lo) / (double)pen.period);
    for (double k = first;; k += 1.0) {
        float start = lo + (float)(k * (double)pen.period);
        if (start > clip_hi) break;
        float end = std::min(start + pen.dash, hi);
        if (end <= clip_lo) continue;
        if (end <= start) continue;
        if (horizontal) append_quad(verts, std::max(start, clip_lo), a, end, b);
        else append_quad(verts, a, std::max(start, clip_lo), b, end);
    }
}

void append_dashed_box(std::vector<float>& verts, const HighlightPen& pen, float min_x, float min_y, float max_x,
                       float max_y) {
    // Grow anything smaller than kHighlightMinPx on screen (a small cell seen
    // from across the die, or a zero-area one) about its own center, so the
    // outline is always drawn around a box thicker than the outline itself and
    // long enough on each side to show as more than one dash.
    float grow_x = (pen.min_world - (max_x - min_x)) * 0.5f;
    if (grow_x > 0.0f) {
        min_x -= grow_x;
        max_x += grow_x;
    }
    float grow_y = (pen.min_world - (max_y - min_y)) * 0.5f;
    if (grow_y > 0.0f) {
        min_y -= grow_y;
        max_y += grow_y;
    }
    // Outer/inner edges of the outline, straddling the box's boundary. The
    // horizontal sides run the full outer width so the corners are solid; the
    // vertical ones then only cover what's left between them.
    const float t = pen.t;
    float ox0 = min_x - t, ox1 = max_x + t, oy0 = min_y - t, oy1 = max_y + t;
    float ix0 = min_x + t, ix1 = max_x - t, iy0 = min_y + t, iy1 = max_y - t;
    append_dashed_side(verts, pen, true, ox0, ox1, oy0, iy0);   // bottom
    append_dashed_side(verts, pen, true, ox0, ox1, iy1, oy1);   // top
    append_dashed_side(verts, pen, false, iy0, iy1, ox0, ix0);  // left
    append_dashed_side(verts, pen, false, iy0, iy1, ix1, ox1);  // right
}

// One edge of a polygon at any angle, dashed the same way: the dash grid
// anchored at the edge's first vertex, and only the stretch inside the view
// walked (Liang-Barsky against the padded viewport).
void append_dashed_edge(std::vector<float>& verts, const HighlightPen& pen, float x0, float y0, float x1, float y1) {
    const float dx = x1 - x0, dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (!(len > 0.0f)) return;
    float u0 = 0.0f, u1 = 1.0f;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {x0 - pen.view.min_x, pen.view.max_x - x0, y0 - pen.view.min_y, pen.view.max_y - y0};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) {
            if (q[i] < 0.0f) return;
            continue;
        }
        const float r = q[i] / p[i];
        if (p[i] < 0.0f) u0 = std::max(u0, r);
        else u1 = std::min(u1, r);
    }
    if (u1 <= u0) return;
    const float ux = dx / len, uy = dy / len;
    const float nx = -uy * pen.t, ny = ux * pen.t;
    const float clip_lo = u0 * len, clip_hi = u1 * len;
    double first = std::floor((double)clip_lo / (double)pen.period);
    for (double k = first;; k += 1.0) {
        float start = (float)(k * (double)pen.period);
        if (start > clip_hi) break;
        float end = std::min(start + pen.dash, clip_hi);
        start = std::max(start, clip_lo);
        if (end <= start) continue;
        // Each dash runs a half-thickness past its ends, so the dashes that
        // meet at a vertex close the corner rather than leaving a notch.
        const float a = start - (start <= 0.0f ? pen.t : 0.0f);
        const float b = end + (end >= len ? pen.t : 0.0f);
        const float ax = x0 + ux * a, ay = y0 + uy * a, bx = x0 + ux * b, by = y0 + uy * b;
        const float v[12] = {ax - nx, ay - ny, bx - nx, by - ny, bx + nx, by + ny,
                             ax - nx, ay - ny, bx + nx, by + ny, ax + nx, ay + ny};
        verts.insert(verts.end(), v, v + 12);
    }
}

// Uploads one frame's worth of highlight quads and draws them in the highlight
// colour. Shared by every outline the viewer draws on request.
void draw_highlight_quads(const std::vector<float>& verts, float alpha = 0.95f) {
    if (verts.empty()) return;  // everything is off screen
    if (!g_highlight_vbo) glGenBuffers(1, &g_highlight_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_highlight_vbo);
    buffer_data_tracked(GL_ARRAY_BUFFER, g_highlight_vbo, (GLsizeiptr)(verts.size() * sizeof(float)),
                        verts.data(), GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glUniform4f(g_loc_color, g_highlight_color[0], g_highlight_color[1], g_highlight_color[2], alpha);
    glUniform1f(g_loc_use_pattern, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(verts.size() / 2));
}

// Draws the selected cell's outlines: one dashed rectangle per box in
// g_highlight_boxes, built as screen-thickness quads. Both properties are there
// to keep them from reading as part of the layout -- a solid thin rectangle is
// exactly what a drawn shape looks like, whereas nothing in a GDSII/OASIS file
// comes out dashed, so the dashes alone say "this is the viewer talking". The
// thickness doesn't depend on glLineWidth (WebGL is free to ignore any width but
// 1) and neither it nor the dash pitch depends on the zoom, so an outline keeps
// the same weight and rhythm at every scale rather than turning into geometry
// the closer you get.
//
// Like draw_measure_line it reuses the layer shader with u_usePattern=0 and
// re-uploads its vertices every frame: they're a function of the camera, and
// off-screen boxes and their dashes are skipped before they cost anything, so
// what's built is bounded by the viewport rather than by the selection.
void draw_cell_highlight() {
    if (g_highlight_boxes.empty()) return;
    const HighlightPen pen = highlight_pen();
    std::vector<float> verts;
    for (size_t i = 0; i + 3 < g_highlight_boxes.size(); i += 4) {
        if (verts.size() >= kMaxHighlightVerts) break;
        append_dashed_box(verts, pen, g_highlight_boxes[i], g_highlight_boxes[i + 1], g_highlight_boxes[i + 2],
                          g_highlight_boxes[i + 3]);
    }
    draw_highlight_quads(verts);
}

// The shape a click on the canvas selected (see setSelection), outlined in the
// same dashed pen as the selected cell's boxes: both are the viewer pointing
// at something you asked about. Drawn along the shape's own edges rather than
// around its box, so a selected L or ring reads as that shape. One smaller
// than kHighlightMinPx on screen gets the grown box instead, which is the only
// way to see where it is from far out.
void draw_selection() {
    if (g_selection_points.empty()) return;
    const HighlightPen pen = highlight_pen();
    std::vector<float> verts;
    if (g_selection_label) {
        // Rebuilt from the anchor every frame, so it follows the text through
        // a zoom: the text keeps its size on screen and so does this.
        const float px = 1.0f / g_zoom, pad = kSelectionLabelPadPx;
        const float x = g_selection_points[0], y = g_selection_points[1];
        append_dashed_box(verts, pen, x + (g_selection_label_box[0] - pad) * px,
                          y + (g_selection_label_box[1] - pad) * px, x + (g_selection_label_box[2] + pad) * px,
                          y + (g_selection_label_box[3] + pad) * px);
        draw_highlight_quads(verts);
        return;
    }
    if (g_selection_points.size() < 4) return;
    const float w = g_selection_box[2] - g_selection_box[0];
    const float h = g_selection_box[3] - g_selection_box[1];
    if (w < pen.min_world && h < pen.min_world) {
        append_dashed_box(verts, pen, g_selection_box[0], g_selection_box[1], g_selection_box[2],
                          g_selection_box[3]);
    } else if (bbox_intersects_view(g_selection_box[0], g_selection_box[2], g_selection_box[1],
                                    g_selection_box[3], pen.view)) {
        const size_t n = g_selection_points.size() / 2;
        for (size_t k = 0; k < n && verts.size() < kMaxHighlightVerts; k++) {
            const size_t m = k + 1 == n ? 0 : k + 1;
            append_dashed_edge(verts, pen, g_selection_points[2 * k], g_selection_points[2 * k + 1],
                               g_selection_points[2 * m], g_selection_points[2 * m + 1]);
        }
    }
    draw_highlight_quads(verts);
}

// The extra selections: each polygon's edges dashed, or its grown box when
// it is smaller than kHighlightMinPx, as draw_selection does the main one.
void draw_extra_selections() {
    if (g_extra_selection_counts.empty()) return;
    const HighlightPen pen = highlight_pen();
    std::vector<float> verts;
    size_t first = 0;
    for (int count : g_extra_selection_counts) {
        const size_t n = (size_t)count;
        const float* p = g_extra_selection_points.data() + 2 * first;
        first += n;
        if (n < 2 || verts.size() >= kMaxHighlightVerts) continue;
        float min_x = HUGE_VALF, min_y = HUGE_VALF, max_x = -HUGE_VALF, max_y = -HUGE_VALF;
        for (size_t k = 0; k < n; k++) {
            min_x = std::min(min_x, p[2 * k]);
            max_x = std::max(max_x, p[2 * k]);
            min_y = std::min(min_y, p[2 * k + 1]);
            max_y = std::max(max_y, p[2 * k + 1]);
        }
        if (max_x - min_x < pen.min_world && max_y - min_y < pen.min_world) {
            append_dashed_box(verts, pen, min_x, min_y, max_x, max_y);
            continue;
        }
        if (!bbox_intersects_view(min_x, max_x, min_y, max_y, pen.view)) continue;
        for (size_t k = 0; k < n; k++) {
            const size_t m = k + 1 == n ? 0 : k + 1;
            append_dashed_edge(verts, pen, p[2 * k], p[2 * k + 1], p[2 * m], p[2 * m + 1]);
        }
    }
    draw_highlight_quads(verts);
}

// Dims everything outside the spotlight boxes: the view is cut along every
// box edge into a grid, and each grid cell that no box covers is drawn over
// in the background color. With at most kMaxSpotlightBoxes boxes that is a
// small grid, and it needs no stencil buffer.
void draw_spotlight() {
    if (g_spotlight_boxes.empty()) return;
    const HighlightPen pen = highlight_pen();
    const ViewRect& v = pen.view;
    std::vector<float> xs = {v.min_x, v.max_x}, ys = {v.min_y, v.max_y};
    const size_t boxes = std::min(g_spotlight_boxes.size() / 4, kMaxSpotlightBoxes);
    for (size_t i = 0; i < boxes; i++) {
        const float* b = &g_spotlight_boxes[4 * i];
        xs.push_back(std::clamp(b[0], v.min_x, v.max_x));
        xs.push_back(std::clamp(b[2], v.min_x, v.max_x));
        ys.push_back(std::clamp(b[1], v.min_y, v.max_y));
        ys.push_back(std::clamp(b[3], v.min_y, v.max_y));
    }
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    std::vector<float> verts;
    for (size_t j = 0; j + 1 < ys.size(); j++) {
        const float cy = (ys[j] + ys[j + 1]) * 0.5f;
        // Runs of uncovered cells along the row, one quad each.
        size_t run = SIZE_MAX;
        for (size_t i = 0; i + 1 <= xs.size(); i++) {
            bool covered = true;
            if (i + 1 < xs.size()) {
                const float cx = (xs[i] + xs[i + 1]) * 0.5f;
                covered = false;
                for (size_t k = 0; k < boxes && !covered; k++) {
                    const float* b = &g_spotlight_boxes[4 * k];
                    covered = cx >= b[0] && cx <= b[2] && cy >= b[1] && cy <= b[3];
                }
            }
            if (!covered && run == SIZE_MAX) run = i;
            if (covered && run != SIZE_MAX) {
                const float x0 = xs[run], x1 = xs[i], y0 = ys[j], y1 = ys[j + 1];
                const float q[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
                verts.insert(verts.end(), q, q + 12);
                run = SIZE_MAX;
            }
        }
    }
    if (verts.empty()) return;
    if (!g_highlight_vbo) glGenBuffers(1, &g_highlight_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_highlight_vbo);
    buffer_data_tracked(GL_ARRAY_BUFFER, g_highlight_vbo, (GLsizeiptr)(verts.size() * sizeof(float)),
                        verts.data(), GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glUniform4f(g_loc_color, g_bg_color[0], g_bg_color[1], g_bg_color[2], kSpotlightDim);
    glUniform1f(g_loc_use_pattern, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(verts.size() / 2));
}

// The hover box: a thin solid outline, at half the highlight's opacity, of
// what a click would select at the current pick level. Grown like a dashed
// box when it is smaller than kHighlightMinPx on screen.
void draw_hover_box() {
    if (!g_hover_box_on) return;
    const HighlightPen pen = highlight_pen();
    float min_x = g_hover_box[0], min_y = g_hover_box[1], max_x = g_hover_box[2], max_y = g_hover_box[3];
    const float grow_x = std::max(0.0f, (pen.min_world - (max_x - min_x)) * 0.5f);
    const float grow_y = std::max(0.0f, (pen.min_world - (max_y - min_y)) * 0.5f);
    min_x -= grow_x;
    max_x += grow_x;
    min_y -= grow_y;
    max_y += grow_y;
    if (!bbox_intersects_view(min_x, max_x, min_y, max_y, pen.view)) return;
    // Half the selection's thickness: one CSS pixel-ish line.
    const float t = pen.t * 0.5f;
    std::vector<float> verts;
    auto quad = [&verts](float x0, float y0, float x1, float y1) {
        const float v[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
        verts.insert(verts.end(), v, v + 12);
    };
    quad(min_x - t, min_y - t, max_x + t, min_y + t);
    quad(min_x - t, max_y - t, max_x + t, max_y + t);
    quad(min_x - t, min_y + t, min_x + t, max_y - t);
    quad(max_x - t, min_y + t, max_x + t, max_y - t);
    draw_highlight_quads(verts, 0.5f);
}

// Defined just below draw_frame with the rest of the frame plumbing; declared
// here because draw_frame itself asks for the next frame while the Go to
// Coordinate flash is still fading.
void request_redraw();

// The Go to Coordinate crosshair, in the same blue as the selected-cell ring:
// both are the viewer pointing at a place you asked about, and the ruler's ink
// and the marker overlay's red already mean other things. Drawn last of the
// annotations so nothing hides the one thing the view was just moved for.
//
// Time-based rather than frame-based, since frames only happen when something
// asks for one -- draw_frame keeps requesting the next one while this is alive,
// and stops as soon as it expires (below), so the flash costs a couple of
// seconds of animation and nothing at all afterwards.
void draw_goto_flash(double now_ms) {
    if (g_goto_start_ms < 0.0) return;
    const double age = std::max(0.0, now_ms - g_goto_start_ms);
    if (age >= kGotoHoldMs + kGotoFadeMs) {
        g_goto_start_ms = -1.0;
        return;
    }
    const float fade =
        age <= kGotoHoldMs ? 1.0f : (float)(1.0 - (age - kGotoHoldMs) / kGotoFadeMs);

    const float gap = kGotoGapPx / g_zoom;
    const float arm = kGotoArmPx / g_zoom;
    const float r = kGotoRingPx / g_zoom;
    const float x = g_goto_x, y = g_goto_y;

    std::vector<float> verts = {
        x - arm, y, x - gap, y,  // west
        x + gap, y, x + arm, y,  // east
        x, y - arm, x, y - gap,  // south
        x, y + gap, x, y + arm,  // north
    };
    constexpr float kPi = 3.14159265358979323846f;
    for (int i = 0; i < kGotoRingSegments; i++) {
        const float a0 = 2.0f * kPi * (float)i / (float)kGotoRingSegments;
        const float a1 = 2.0f * kPi * (float)(i + 1) / (float)kGotoRingSegments;
        verts.insert(verts.end(), {x + r * std::cos(a0), y + r * std::sin(a0),
                                   x + r * std::cos(a1), y + r * std::sin(a1)});
    }

    if (!g_goto_vbo) glGenBuffers(1, &g_goto_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_goto_vbo);
    buffer_data_tracked(GL_ARRAY_BUFFER, g_goto_vbo, (GLsizeiptr)(verts.size() * sizeof(float)),
                        verts.data(), GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(g_loc_position);
    glVertexAttribPointer(g_loc_position, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glUniform4f(g_loc_color, g_highlight_color[0], g_highlight_color[1], g_highlight_color[2],
                0.95f * fade);
    glUniform1f(g_loc_use_pattern, 0.0f);
    glDrawArrays(GL_LINES, 0, (GLsizei)(verts.size() / 2));
}

// The layer pass: every visible layer's geometry, and nothing else. Split out
// of draw_frame because it has two possible targets -- the canvas, and the
// offscreen cache the reprojection path reads (see the g_cache_* declarations)
// -- which differ only in the resolution uniform and the bound framebuffer,
// both of which the caller sets.
// The copies of repeated cells the layer draws dropped for being under
// kSmallInstancePx (see kVertexShaderSrc), each drawn as one filled box in
// its group's first shown layer's color. After every layer, so a box is not
// buried under a large shape it sits in. Merge Overlaps draws every copy's
// own geometry instead, since its mask is built per layer.
// Sets up an instanced batch's draw for its small copies: false when every
// copy is small, so the batch's geometry is skipped (the boxes stand in for
// all of it); otherwise u_boxMode 1 when some are, so the vertex shader
// drops those, or 0 when none are.
bool set_small_instance_mode(const InstancedBatch& batch) {
    if (batch.extent_max * g_zoom < kSmallInstancePx) return false;
    if (batch.extent_min * g_zoom >= kSmallInstancePx) {
        glUniform1i(g_loc_box_mode, 0);
        return true;
    }
    glUniform1i(g_loc_box_mode, 1);
    glUniform4fv(g_loc_unit_box, 1, batch.unit_box);
    return true;
}

void draw_small_instance_boxes(const ViewRect& view, uint64_t* out_draw_calls) {
    if (g_small_groups.empty()) return;
    std::unordered_map<uint64_t, const LayerBuffer*> shown;
    for (const LayerBuffer& layer : g_layers) {
        if (!layer.visible || g_slot_alpha[layer.source] <= 0.0f) continue;
        shown[((uint64_t)layer.source << 48) ^ layer.tag()] = &layer;
    }
    glUniform1i(g_loc_box_mode, 2);
    glUniform1f(g_loc_use_pattern, 0.0f);
    for (const SmallInstanceGroup& group : g_small_groups) {
        if (!bbox_intersects_view(group.world_box[0], group.world_box[2], group.world_box[1], group.world_box[3],
                                  view)) {
            continue;
        }
        const LayerBuffer* layer = nullptr;
        for (uint64_t tag : group.tags) {
            auto it = shown.find(((uint64_t)group.slot << 48) ^ tag);
            if (it != shown.end()) {
                layer = it->second;
                break;
            }
        }
        if (!layer) continue;
        if (group.extent_min * g_zoom >= kSmallInstancePx) continue;  // no copy is small
        std::array<float, 4> color = slot_color(*layer, layer->frame_color);
        color[3] *= 0.75f;
        glUniform4fv(g_loc_color, 1, color.data());
        glUniform4fv(g_loc_unit_box, 1, group.unit_box);
        glBindVertexArray(group.vao);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 6, group.instance_count);
        (*out_draw_calls)++;
    }
    glUniform1i(g_loc_box_mode, 0);
}

void draw_layers(const ViewRect& view, uint64_t* out_polygons, int* out_layers_drawn,
                 uint64_t* out_draw_calls) {
    glUniform1f(g_loc_small_px, kSmallInstancePx);
    // No per-polygon or per-tile culling: every on-screen layer draws in
    // exactly one glDrawArrays (fill) + one glDrawElements (outline) call,
    // full stop. An earlier version tried to fall back to a per-polygon
    // culled draw loop when a layer was only partially on screen (i.e. most
    // zoom levels between "fit to window" and "zoomed in on a small area"),
    // but that fallback issued one draw call per remaining visible polygon
    // and was the actual bottleneck -- worse than just drawing everything
    // unconditionally. The only skip left is the layer-level bbox check
    // below, which is O(number of layers), not O(number of polygons).
    for (const LayerBuffer& layer : g_layers) {
        if (!layer.visible) continue;
        // A slot crossfaded fully out draws nothing at all, rather than
        // drawing everything at zero alpha: at either end of the blend slider
        // this is exactly the cost of viewing that layout on its own.
        if (g_slot_alpha[layer.source] <= 0.0f) continue;
        if (!bbox_intersects_view(layer.min_x, layer.max_x, layer.min_y, layer.max_y, view)) continue;

        const std::array<float, 4> fill_color = slot_color(layer, layer.fill_color);
        const std::array<float, 4> frame_color = slot_color(layer, layer.frame_color);

        (*out_layers_drawn)++;
        (*out_polygons) += layer.polygon_count;

        if (g_merge_mode) {
            draw_layer_merged(layer);
            // The mask pass draws the same geometry draw_layer_coverage would,
            // plus one fullscreen composite.
            (*out_draw_calls) += 1 + (layer.fill_vao ? 1 : 0) +
                                (layer.outline_vao && layer.outline_index_count ? 1 : 0);
            for (const InstancedBatch& batch : layer.instanced_batches) {
                (*out_draw_calls) += (batch.fill_vao ? 1 : 0) +
                                    (batch.outline_vao && batch.outline_index_count ? 1 : 0);
            }
            continue;
        }

        // Every fill on the layer, then every outline -- rather than fill and
        // outline together per batch, which is how this used to run. The
        // uniforms below differ only between the two kinds of draw, so this
        // orders them into two settings per layer instead of two per batch,
        // and a chip's worth of batches made that the bulk of the frame. It
        // also stops one batch's outline being buried under the next batch's
        // fill.
        //
        // Reused cells draw from the same loop as the layer's own geometry:
        // one unique unit shape drawn instance_count times, each placed by a
        // per-instance 2x3 affine (see a_iCol0/a_iCol1/a_iTranslate in
        // kVertexShaderSrc). Pointing the attributes at that affine buffer is
        // part of the batch's VAO, so binding it is the whole setup.
        if (g_show_infill) {
            const std::array<float, 4> drawn_fill = solid_fill_color(fill_color);
            glUniform4fv(g_loc_color, 1, drawn_fill.data());
            const fill_patterns::Pattern& pattern = pattern_of(layer);
            glUniform1f(g_loc_use_pattern, g_solid_fill ? 0.0f : 1.0f);
            glUniform1i(g_loc_pattern_layer, layer.pattern);
            glUniform2i(g_loc_pattern_size, pattern.width, pattern.height);
            glUniform1i(g_loc_pattern_shift, layer.pattern_shift);
            if (layer.fill_vao) {
                // Fill vertices are triangles laid back-to-back with no
                // loop-closing constraint, so the whole layer draws correctly
                // in one shot -- no indices needed.
                glBindVertexArray(layer.fill_vao);
                glDrawElements(GL_TRIANGLES, layer.fill_index_count, GL_UNSIGNED_INT, 0);
                (*out_draw_calls)++;
            }
            for (const InstancedBatch& batch : layer.instanced_batches) {
                if (!batch.fill_vao) continue;
                if (!set_small_instance_mode(batch)) continue;
                glBindVertexArray(batch.fill_vao);
                glDrawElementsInstanced(GL_TRIANGLES, batch.fill_index_count, GL_UNSIGNED_INT, 0, batch.instance_count);
                (*out_draw_calls)++;
            }
            glUniform1i(g_loc_box_mode, 0);
        }

        glUniform4fv(g_loc_color, 1, frame_color.data());
        glUniform1f(g_loc_use_pattern, 0.0f);
        if (layer.outline_vao && layer.outline_index_count) {
            // outline_ebo holds every polygon's boundary as explicit edge
            // pairs (see upload_geometry), so this one glDrawElements call
            // draws every outline polygon on the layer. Each edge is its own
            // independent primitive, so unrelated polygons can't get
            // connected and no restart markers are needed.
            glBindVertexArray(layer.outline_vao);
            glDrawElements(GL_LINES, layer.outline_index_count, GL_UNSIGNED_INT, 0);
            (*out_draw_calls)++;
        }
        for (const InstancedBatch& batch : layer.instanced_batches) {
            if (!batch.outline_vao || !batch.outline_index_count) continue;
            if (!set_small_instance_mode(batch)) continue;
            glBindVertexArray(batch.outline_vao);
            glDrawElementsInstanced(GL_LINES, batch.outline_index_count, GL_UNSIGNED_INT, 0,
                                    batch.instance_count);
            (*out_draw_calls)++;
        }
        glUniform1i(g_loc_box_mode, 0);
    }
    if (!g_merge_mode) draw_small_instance_boxes(view, out_draw_calls);
}


// Renders the layer pass into the cache texture at the current camera, over a
// region kCacheMargin times the canvas in each dimension so a drag has
// somewhere to go before it runs off the edge of what was rendered.
void render_layer_cache(uint64_t* polys, int* layers, uint64_t* draws) {
    glBindFramebuffer(GL_FRAMEBUFFER, g_cache_fbo);
    glViewport(0, 0, g_cache_width, g_cache_height);
    // Transparent, not the background colour: the grid is drawn under this on
    // the canvas and has to show through wherever no layer covers.
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g_program);
    glUniform2f(g_loc_resolution, (float)g_cache_width, (float)g_cache_height);
    glUniform2f(g_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_loc_zoom, g_zoom);
    // The cache's pixels are the canvas's shifted by its margin (see
    // kCacheFragmentShaderSrc), so the pattern is shifted back by the same
    // amount: a settled frame then puts every pattern pixel exactly where a
    // direct draw would.
    glUniform2i(g_loc_pattern_phase, kPatternPhase - (g_cache_width - g_canvas_width) / 2,
                kPatternPhase - (g_cache_height - g_canvas_height) / 2);
    draw_layers(view_rect_for(g_cache_width, g_cache_height), polys, layers, draws);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_canvas_width, g_canvas_height);

    g_cache_filled = true;
    g_cache_zoom = g_zoom;
    g_cache_pan_x = g_pan_x;
    g_cache_pan_y = g_pan_y;
    g_cache_epoch = g_layer_epoch;
    g_cache_infill = g_show_infill;
    g_cache_solid_fill = g_solid_fill;
    for (int i = 0; i < kSlotCount; i++) g_cache_slot_alpha[i] = g_slot_alpha[i];
    g_cache_stat_polygons = *polys;
    g_cache_stat_layers = *layers;
    g_cache_stat_draws = *draws;
}

// Paints the cached layers onto the canvas under the current camera.
void composite_layer_cache() {
    glUseProgram(g_cache_program);
    glUniform2f(g_cache_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_cache_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_cache_loc_zoom, g_zoom);
    glUniform2f(g_cache_loc_cache_resolution, (float)g_cache_width, (float)g_cache_height);
    glUniform2f(g_cache_loc_cache_offset, g_cache_pan_x, g_cache_pan_y);
    glUniform1f(g_cache_loc_cache_zoom, g_cache_zoom);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_cache_tex);
    // The cache holds premultiplied colour: it was blended over a transparent
    // clear with the normal source-over function, which leaves colour already
    // scaled by coverage. Compositing it needs GL_ONE for the source factor,
    // or the alpha is applied a second time and everything drawn at less than
    // full opacity comes back darker than it was rendered.
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    // Same as the other fullscreen passes: the triangle comes from
    // gl_VertexID, so a_position must not be an enabled array.
    glBindVertexArray(g_vao);
    glDisableVertexAttribArray(g_loc_position);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(g_program);
}

bool draw_frame(double time, void* /*userData*/) {
    g_frame_requested = false;
    g_frame_handle = 0;
    // Destroyed between the request and the frame (see destroyRenderer).
    if (!g_gl_ready) return false;
    // `time` is the rAF timestamp (ms); the delta between consecutive frames
    // is the real end-to-end frame time while interaction keeps frames
    // coming. Gaps over 500ms are idle time between interactions, not
    // rendering -- skip those.
    if (g_last_frame_timestamp > 0.0) {
        double dt = time - g_last_frame_timestamp;
        if (dt > 0.0 && dt < 500.0) {
            g_frame_ms_ema = g_frame_ms_ema <= 0.0f ? (float)dt : g_frame_ms_ema * 0.8f + (float)dt * 0.2f;
        }
    }
    g_last_frame_timestamp = time;
    // Markers may load before the GDS finishes parsing -- keep drawing them
    // (and everything else) even with no layers yet.
    if (g_layers.empty() && !markers_present()) return false;

    glClearColor(g_bg_color[0], g_bg_color[1], g_bg_color[2], 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindVertexArray(g_vao);
    // Under everything: the grid program has no attributes of its own, so it
    // needs nothing from the VAO beyond it being bound (same as merge mode's
    // composite pass), and it leaves the program switched, which the layer
    // uniforms below immediately correct.
    draw_grid();
    uint64_t frame_visible_polygons = 0;
    int frame_layers_drawn = 0;
    uint64_t frame_draw_calls = 0;

    // Whether this frame's layers can come from the cache instead of from the
    // geometry (see the g_cache_* declarations). Merge mode and the difference
    // highlight are excluded: both rasterize per layer into the coverage mask
    // at the canvas resolution and composite out of it, so neither survives
    // being rendered at the cache's larger extent and reprojected. And below
    // kCacheMinFrameMs there is nothing to win -- the layout already draws
    // faster than the copy would cost.
    const bool cache_available = g_cache_fbo != 0 && g_cache_width > 0 && g_cache_height > 0 &&
                                 !g_merge_mode && !g_diff_highlight &&
                                 g_cache_stat_polygons > g_cache_min_polygons;

    // Anything that changes what a layer looks like drops the cache. Compared
    // here rather than hooked into each setter, so a toggle added later cannot
    // leave a stale image on screen by forgetting to invalidate.
    if (g_cache_filled &&
        (g_cache_epoch != g_layer_epoch || g_cache_infill != g_show_infill ||
         g_cache_solid_fill != g_solid_fill ||
         g_cache_slot_alpha[0] != g_slot_alpha[0] || g_cache_slot_alpha[1] != g_slot_alpha[1])) {
        g_cache_filled = false;
    }

    if (!cache_available) {
        glUseProgram(g_program);
        glUniform2f(g_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
        glUniform2f(g_loc_offset, g_pan_x, g_pan_y);
        glUniform1f(g_loc_zoom, g_zoom);
        glUniform2i(g_loc_pattern_phase, kPatternPhase, kPatternPhase);
        draw_layers(current_view_rect(), &frame_visible_polygons, &frame_layers_drawn,
                    &frame_draw_calls);
        // What the layer pass just cost, which is what decides whether the
        // next frame is allowed to use the cache.
        g_cache_stat_polygons = frame_visible_polygons;
        g_cache_filled = false;
        g_cache_stale = false;
    } else {
        const bool moved_since_last_frame = g_zoom != g_prev_frame_zoom ||
                                            g_pan_x != g_prev_frame_pan_x ||
                                            g_pan_y != g_prev_frame_pan_y;
        const bool differs = !g_cache_filled || g_zoom != g_cache_zoom ||
                             g_pan_x != g_cache_pan_x || g_pan_y != g_cache_pan_y;
        // Every frame the camera moves restarts the settle timer, so the real
        // render lands once, after the gesture stops, instead of repeatedly
        // during it.
        if (moved_since_last_frame) g_cache_stale_since_ms = time;
        if (!g_cache_filled || (differs && time - g_cache_stale_since_ms >= kCacheSettleMs)) {
            render_layer_cache(&frame_visible_polygons, &frame_layers_drawn, &frame_draw_calls);
        } else {
            // A reprojected frame draws no geometry, so it has no counts of
            // its own -- report what is actually on screen, which is what the
            // last real render put there.
            frame_visible_polygons = g_cache_stat_polygons;
            frame_layers_drawn = g_cache_stat_layers;
            frame_draw_calls = g_cache_stat_draws;
        }
        composite_layer_cache();
        frame_draw_calls++;
        g_cache_stale = g_zoom != g_cache_zoom || g_pan_x != g_cache_pan_x ||
                        g_pan_y != g_cache_pan_y;
        // Keep frames coming while what is on screen is a reprojection, so
        // there is a frame to render the real thing in once the camera stops.
        if (g_cache_stale) request_redraw();
    }
    g_prev_frame_zoom = g_zoom;
    g_prev_frame_pan_x = g_pan_x;
    g_prev_frame_pan_y = g_pan_y;

    // Everything below draws with g_program's camera uniforms, which the cache
    // path leaves wrong: render_layer_cache sets u_resolution to the cache's
    // larger size, and a reprojected frame never sets the camera at all. Left
    // alone, the ruler, labels, markers and highlights draw shrunk toward the
    // canvas centre and a gesture behind, so they stop lining up with the
    // pointer on exactly the layouts big enough to use the cache.
    glUseProgram(g_program);
    glUniform2f(g_loc_resolution, (float)g_canvas_width, (float)g_canvas_height);
    glUniform2f(g_loc_offset, g_pan_x, g_pan_y);
    glUniform1f(g_loc_zoom, g_zoom);

    // Back to the shared VAO before anything else draws. Everything below
    // points attributes at its own buffers, and those calls write into
    // whichever VAO is bound -- leaving a batch's VAO bound would have them
    // quietly rewrite that batch's setup for every later frame.
    glBindVertexArray(g_vao);
    // Over the blended geometry and under everything that has to stay
    // readable on top of it.
    draw_diff_highlight();
    draw_text();
    draw_ports();
    draw_markers();
    // Over the geometry and the marker overlay (it's an answer to a question
    // about the layout, so it can't be buried by it), under the ruler.
    // Under every outline, so the boxes around what is lit stay sharp.
    draw_spotlight();
    draw_cell_highlight();
    draw_hover_box();
    draw_extra_selections();
    draw_selection();
    draw_measure_line();
    draw_edge_measurements();
    draw_goto_flash(time);
    // The flash is the only thing here that changes without an input event, so
    // it -- and only it -- keeps the frames coming while it lasts.
    if (g_goto_start_ms >= 0.0) request_redraw();
    update_measure_labels();
    // Here rather than at each camera-moving entry point: the world coordinate
    // under a stationary pointer changes with every one of them (wheel zoom,
    // Reset View, a marker/cell row framing the view, a resize), and they all
    // end in a redraw. Pointer *moves* that leave the camera alone are the one
    // case this misses, so on_mousemove calls it directly as well.
    update_coord_readout();
    update_render_stats(frame_visible_polygons, frame_layers_drawn, (int)g_layers.size(),
                        frame_draw_calls);
    return false;
}

// Redraw-on-demand, not a ticking loop: only called from handlers that
// actually change state (resize, new data, drag move, wheel, .lyp load).
void request_redraw() {
    if (!g_gl_ready || g_frame_requested) return;
    g_frame_requested = true;
    g_frame_handle = emscripten_request_animation_frame(draw_frame, nullptr);
}

// Sizes the drawing buffer to the canvas *element*, not to the window.
//
// The two are the same thing only when the viewer fills the page, which is
// what the quick start does and what this used to assume. A <gds-lens> is a
// component, though, and one in a card on a page of cards is neither the
// window's size nor its shape -- and every consequence of getting this wrong
// is silent. CSS stretches the buffer over the element's box, so a viewer
// shaped differently from the window draws a distorted layout; g_canvas_width
// is what screen_to_world divides by, so the mouse readout, the ruler, the
// right-click coordinate and zoom-at-cursor all answer for a pixel the pointer
// is not on; and each viewer allocates a window-sized buffer plus a 2x
// supersampled mask no matter how small it is on screen.
//
// clientWidth/Height are CSS pixels, which is the unit the rest of this file
// means by "canvas pixels" (see getCoordinateTextAt) and the unit Emscripten
// reports mouse positions in, so the mouse math lines up by construction. No
// devicePixelRatio scaling, as before -- that is a sharpness question, and a
// separate one.
//
// Called at init, on a window resize, and from the ResizeObserver viewer.js
// attaches to the canvas, which is what catches an element that changes size
// while the window does not.
void resize_canvas() {
    val canvas = dom_root().call<val>("getElementById", std::string("glCanvas"));
    int width = canvas["clientWidth"].as<int>();
    int height = canvas["clientHeight"].as<int>();
    // Zero means the element has no layout yet (still being mounted, or
    // display:none). A zero viewport is not a thing GL can be handed, and
    // clamping to 1x1 would frame the design against a pixel; fall back to the
    // window, which is the old behaviour, and let the ResizeObserver correct it
    // as soon as there is a box to measure.
    if (width <= 0 || height <= 0) {
        val window = val::global("window");
        width = window["innerWidth"].as<int>();
        height = window["innerHeight"].as<int>();
    }
    g_canvas_width = width;
    g_canvas_height = height;

    canvas.set("width", width);
    canvas.set("height", height);

    glViewport(0, 0, width, height);

    // Keep merge mode's coverage mask at canvas size * g_mask_scale -- the
    // composite pass addresses a scale x scale block per canvas pixel (the
    // supersampling that anti-aliases merge mode).
    if (g_mask_tex) {
        GLint max_tex = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
        g_mask_scale = (2 * width <= max_tex && 2 * height <= max_tex) ? 2 : 1;
        glBindTexture(GL_TEXTURE_2D, g_mask_tex);
        // RG8 rather than R8 because the difference highlight writes two
        // layouts' coverage into one mask in two passes under glColorMask (see
        // draw_diff_highlight) and needs to compare them in a single tap.
        // Merge mode reads .r and is unaffected.
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, width * g_mask_scale, height * g_mask_scale, 0, GL_RG,
                     GL_UNSIGNED_BYTE, nullptr);
        // Two bytes per texel; the mask is allocated whether or not merge mode
        // or the difference highlight is on, so this counts unconditionally
        // (see g_mask_tex_bytes).
        g_mask_tex_bytes = (uint64_t)(width * g_mask_scale) * (uint64_t)(height * g_mask_scale) * 2u;
        // Merge mode failing at the FBO level shows as a blank canvas with no
        // other symptom (the mask reads all-zero and the composite discards
        // everything) -- check loudly here instead. Never triggered on a
        // conformant WebGL2 impl; exists because an earlier MSAA-based mask
        // did exactly that silently.
        glBindFramebuffer(GL_FRAMEBUFFER, g_mask_fbo);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLenum err = glGetError();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE || err != GL_NO_ERROR) {
            EM_ASM({ console.warn('[GDS] merge-mode mask FBO incomplete: status 0x' + $0.toString(16) +
                                  ', glGetError 0x' + $1.toString(16)); },
                   (int)status, (int)err);
        }
    }
    // The layer cache, at the canvas size plus its margin. Reallocating drops
    // whatever was in it, which is right: it was rendered for the old shape.
    if (g_cache_tex && g_cache_fbo) {
        // The margin is added as an even number of pixels per side, which is
        // what makes a settled frame exact rather than merely close. At the
        // cache's own camera the reprojection maps canvas pixel centres onto
        // texel centres offset by (cacheResolution - resolution) / 2; an odd
        // difference puts every sample half a texel out and LINEAR filtering
        // then blurs the whole image by half a pixel, permanently, on a tool
        // whose entire job is showing exactly where an edge is.
        int pad_x = (int)((float)width * (kCacheMargin - 1.0f) * 0.5f);
        int pad_y = (int)((float)height * (kCacheMargin - 1.0f) * 0.5f);
        int cache_w = width + 2 * pad_x;
        int cache_h = height + 2 * pad_y;
        GLint max_tex = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
        if (max_tex > 0) {
            if (cache_w > max_tex) cache_w = max_tex;
            if (cache_h > max_tex) cache_h = max_tex;
        }
        g_cache_width = cache_w;
        g_cache_height = cache_h;
        glBindTexture(GL_TEXTURE_2D, g_cache_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, cache_w, cache_h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        g_cache_tex_bytes = (uint64_t)cache_w * (uint64_t)cache_h * 4u;
        glBindFramebuffer(GL_FRAMEBUFFER, g_cache_fbo);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            // The cache is an optimisation: losing it costs frame rate on a
            // large layout and nothing else, so drop it rather than fail.
            EM_ASM({ console.warn('[GDS] layer cache FBO incomplete; drawing every frame in full'); });
            glDeleteFramebuffers(1, &g_cache_fbo);
            g_cache_fbo = 0;
            g_cache_tex_bytes = 0;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        g_cache_filled = false;
    }
    clamp_pan();
    update_scale_bar();
    request_redraw();
}

// Releases one comparison slot's geometry and drops its entries from the
// layer table, leaving the other slot's untouched. `slot < 0` means every
// slot, which is what clear_layers() below asks for.
//
// The shared view state cleared afterwards is deliberately *not* per slot.
// Cell outlines are bare world rectangles with no record of which layout they
// were drawn around, the label ranges index into g_layers and cannot survive
// entries being erased from the middle of it, and rulers are anchored to
// geometry that may be the geometry going away. All three are cheap for the
// viewer to put back and misleading if they linger, so any slot load clears
// them, exactly as any load did when there was only one slot.
void clear_layers_for_slot(int slot) {
    invalidate_frame_cache();
    // The instance buffers these VAOs read are the batches', freed below.
    g_small_groups.erase(std::remove_if(g_small_groups.begin(), g_small_groups.end(),
                                        [slot](SmallInstanceGroup& group) {
                                            if (slot >= 0 && group.slot != slot) return false;
                                            if (group.vao) glDeleteVertexArrays(1, &group.vao);
                                            return true;
                                        }),
                         g_small_groups.end());
    for (LayerBuffer& layer : g_layers) {
        if (slot >= 0 && layer.source != slot) continue;
        if (layer.outline_vbo) delete_buffer_tracked(&layer.outline_vbo);
        if (layer.outline_ebo) delete_buffer_tracked(&layer.outline_ebo);
        if (layer.fill_ebo) delete_buffer_tracked(&layer.fill_ebo);
        // VAOs hold no storage of their own, so they are outside the byte
        // accounting -- but there is one per draw, so they are the most
        // numerous GL object here and leaking them would be the largest leak.
        if (layer.fill_vao) glDeleteVertexArrays(1, &layer.fill_vao);
        if (layer.outline_vao) glDeleteVertexArrays(1, &layer.outline_vao);
        for (InstancedBatch& batch : layer.instanced_batches) {
            if (batch.fill_ebo) delete_buffer_tracked(&batch.fill_ebo);
            if (batch.outline_vbo) delete_buffer_tracked(&batch.outline_vbo);
            if (batch.outline_ebo) delete_buffer_tracked(&batch.outline_ebo);
            if (batch.instance_vbo) delete_buffer_tracked(&batch.instance_vbo);
            if (batch.fill_vao) glDeleteVertexArrays(1, &batch.fill_vao);
            if (batch.outline_vao) glDeleteVertexArrays(1, &batch.outline_vao);
        }
    }
    if (slot < 0) {
        g_layers.clear();
        for (int i = 0; i < kSlotCount; i++) {
            g_slot_bbox[i][0] = HUGE_VALF;
            g_slot_bbox[i][1] = -HUGE_VALF;
            g_slot_bbox[i][2] = HUGE_VALF;
            g_slot_bbox[i][3] = -HUGE_VALF;
            g_slot_polygons[i] = 0;
            g_slot_labels[i] = 0;
        }
    } else {
        g_layers.erase(std::remove_if(g_layers.begin(), g_layers.end(),
                                      [slot](const LayerBuffer& l) { return l.source == slot; }),
                       g_layers.end());
        g_slot_bbox[slot][0] = HUGE_VALF;
        g_slot_bbox[slot][1] = -HUGE_VALF;
        g_slot_bbox[slot][2] = HUGE_VALF;
        g_slot_bbox[slot][3] = -HUGE_VALF;
        g_slot_polygons[slot] = 0;
        g_slot_labels[slot] = 0;
    }
    // The outlines point at cells in the geometry that's going away. viewer.js
    // re-selects the same row after a reload (renderHierarchy) and so puts them
    // back; dropping them here is what stops a *different* file inheriting
    // rectangles drawn around nothing.
    g_highlight_boxes.clear();
    g_hover_box_on = false;
    g_extra_selection_points.clear();
    g_extra_selection_counts.clear();
    g_spotlight_boxes.clear();
    // And the selected shape, when it came from the layout being replaced.
    if (slot < 0 || g_selection_slot == slot) {
        g_selection_points.clear();
        g_selection_slot = -1;
    }
    // Same reasoning for the Go to Coordinate crosshair: it marks a spot in the
    // file being replaced.
    g_goto_start_ms = -1.0;
    // The label ranges index into g_layers -- they can't outlive it.
    g_text_ranges.clear();
    g_total_labels = g_slot_labels[0] + g_slot_labels[1];
    g_total_polygons = g_slot_polygons[0] + g_slot_polygons[1];
    g_labels_drawn = 0;
    g_text_dirty = true;
}

void clear_layers() { clear_layers_for_slot(-1); }

// Recomputes the pan-clamp box and the "Reset View" framing over the union of
// whatever slots currently hold geometry.
//
// Over the union rather than over one layout because two revisions of a design
// do not have identical extents, and whichever part falls outside the other's
// box would otherwise be unreachable -- the camera would refuse to pan to it.
// This is also the bug that could not be fixed while a comparison was two
// separate viewers: each clamped against its own bbox, so the two panes
// provably drifted apart at the extremes. One camera over one union has
// nothing to drift from.
void refit_to_union() {
    float min_x = std::min(g_slot_bbox[0][0], g_slot_bbox[1][0]);
    float max_x = std::max(g_slot_bbox[0][1], g_slot_bbox[1][1]);
    float min_y = std::min(g_slot_bbox[0][2], g_slot_bbox[1][2]);
    float max_y = std::max(g_slot_bbox[0][3], g_slot_bbox[1][3]);

    if (min_x > max_x) {
        g_bbox_min_x = HUGE_VALF;
        g_bbox_max_x = -HUGE_VALF;
        g_bbox_min_y = HUGE_VALF;
        g_bbox_max_y = -HUGE_VALF;
        g_fit_zoom = 1.0f;
        g_fit_pan_x = 0.0f;
        g_fit_pan_y = 0.0f;
        return;
    }

    g_bbox_min_x = min_x;
    g_bbox_max_x = max_x;
    g_bbox_min_y = min_y;
    g_bbox_max_y = max_y;
    double width = (double)max_x - (double)min_x;
    double height = (double)max_y - (double)min_y;
    g_fit_pan_x = (float)(min_x + width / 2.0);
    g_fit_pan_y = (float)(min_y + height / 2.0);
    double zoom_x = g_canvas_width / (width > 0 ? width : 1.0);
    double zoom_y = g_canvas_height / (height > 0 ? height : 1.0);
    g_fit_zoom = (float)(std::min(zoom_x, zoom_y) * 0.85);
}

// A 2D affine map x' = a*x + b*y + tx, y' = c*x + d*y + ty. Used to track the
// accumulated transform down a reference tree without materializing
// geometry at every level (see collect_instanced) -- gdstk's own
// Reference::transform composes Reference structs directly, but we need to
// split a reference's transform into its linear part (mag/x_reflection/
// rotation) and translation part (origin) separately, since only the
// translation varies across one repeated reference's instances.
struct Affine2D {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0;
    double tx = 0.0, ty = 0.0;

    Vec2 apply_point(const Vec2& p) const { return {a * p.x + b * p.y + tx, c * p.x + d * p.y + ty}; }
    Vec2 apply_linear(const Vec2& p) const { return {a * p.x + b * p.y, c * p.x + d * p.y}; }
};

// Composes two affine maps so that the result's apply_point matches
// outer.apply_point(inner.apply_point(p)) for any point p.
Affine2D compose_affine(const Affine2D& outer, const Affine2D& inner) {
    Affine2D r;
    r.a = outer.a * inner.a + outer.b * inner.c;
    r.b = outer.a * inner.b + outer.b * inner.d;
    r.c = outer.c * inner.a + outer.d * inner.c;
    r.d = outer.c * inner.b + outer.d * inner.d;
    Vec2 t = outer.apply_point({inner.tx, inner.ty});
    r.tx = t.x;
    r.ty = t.y;
    return r;
}

// Linear-only part (magnification, x_reflection, rotation) of a Reference's
// own transform -- mirrors the per-point math in
// Reference::repeat_and_transform, minus the +origin/+offset translation
// term, which collect_instanced applies separately per instance.
Affine2D reference_linear_transform(const Reference* ref) {
    double mag = ref->magnification;
    double ca = cos(ref->rotation), sa = sin(ref->rotation);
    double sy = ref->x_reflection ? -1.0 : 1.0;
    Affine2D t;
    t.a = mag * ca;
    t.b = -mag * sy * sa;
    t.c = mag * sa;
    t.d = mag * sy * ca;
    return t;
}

// The full transform (linear part + origin translation) a reference applies
// to its target cell's local coordinates. offset is the extra per-copy
// displacement from the reference's repetition (see get_offsets); (0,0) for a
// plain non-repeated reference.
Affine2D reference_placement(const Reference* ref, const Vec2& offset) {
    Affine2D t = reference_linear_transform(ref);
    t.tx = ref->origin.x + offset.x;
    t.ty = ref->origin.y + offset.y;
    return t;
}

// One reused cell's worth of geometry: a single "unit shape" in the cell's
// own local frame (see build_instance_templates) plus one per-instance 2x3
// affine mapping that unit shape into world space -- one entry per place the
// cell ends up drawn. The unit shape is triangulated/uploaded once regardless
// of how many instances there are, which is the whole point: a cell placed
// 800k times (as one AREF or 800k separate SREFs) costs one shape plus 800k
// cheap affines instead of 800k full copies.
// One label picked up during the flatten, with its origin already in world
// space. Collected into per-tag buckets alongside the polygons (a label lives
// on a (layer, texttype) pair, which shares the Tag encoding with
// (layer, datatype)) so labels inherit the color and visibility of the layer
// they belong to.
struct CollectedLabel {
    double x, y;
    uint8_t anchor;
    std::string text;
};

// Ceiling on how many labels one layout contributes. A label costs its text
// plus ~40 bytes and is kept for the life of the view (see TextLabel), and a
// cell holding a few pins placed 100k times can produce millions of them --
// well past the point where any of them is readable. Collection stops here
// rather than growing without bound; the viewer logs that it happened.
constexpr uint64_t kMaxLabels = 200000;

struct LabelSink {
    std::unordered_map<uint64_t, std::vector<CollectedLabel>> by_tag;
    uint64_t count = 0;
    bool capped = false;
    // False on every parse shard but the one that owns labels: text isn't
    // filtered by layer at read time, so each shard sees the whole design's
    // labels and only one of them may keep them (see parseGdsToLayers).
    bool enabled = true;

    void add(uint64_t tag, double x, double y, uint8_t anchor, const char* text) {
        if (!enabled) return;
        // Empty text draws nothing -- dropping it here keeps it from creating
        // a layer entry (and a sidebar row) of its own.
        if (text == nullptr || text[0] == '\0') return;
        if (count >= kMaxLabels) {
            capped = true;
            return;
        }
        by_tag[tag].push_back({x, y, anchor, std::string(text)});
        count++;
    }
};

// One layer's flattened polygons, in world space (or, for an instanced cell's
// unit shape, in that cell's own frame): float words in the same blocks the
// shape store uses (see layout_reader.hpp), which is what lets a cell's own
// geometry become flattened geometry in place.
struct WorldLayer {
    layout_reader::BlockList list;
};
// Keyed by gdstk Tag (layer + datatype), not layer number -- see LayerBuffer.
using WorldLayers = std::unordered_map<uint64_t, WorldLayer>;

struct InstanceGroupPolys {
    WorldLayers by_layer_unit;
    std::vector<Affine2D> instances;
};

// The parse's shape store while parseGdsToLayers runs (see layout_reader.hpp):
// every cell's own polygons, apart from the few with properties that stay in
// the Library. Null outside a parse.
layout_reader::ShapeStore* g_shapes = nullptr;

// How many more times the flatten will read each cell's own geometry (see
// compute_visit_counts). The read that brings a cell to zero is its last, so
// it moves the cell's polygons into the flattened layers instead of copying
// them, and frees whatever of the cell's geometry is left.
std::unordered_map<const Cell*, double> g_visits_left;

// One polygon's points, from `src` (n points, two words each) through `m`,
// appended to `out` as float world coordinates. `src_int` says whether the
// words are int32 database units (a cell's stored shape) or floats already.
void append_transformed(layout_reader::BlockList& out, const uint32_t* src, uint32_t n, bool src_int,
                        const Affine2D& m) {
    uint32_t* dst = out.append(n);
    for (uint32_t k = 0; k < n; k++) {
        const double x = src_int ? (double)layout_reader::word_int(src[2 * k]) : layout_reader::word_float(src[2 * k]);
        const double y =
            src_int ? (double)layout_reader::word_int(src[2 * k + 1]) : layout_reader::word_float(src[2 * k + 1]);
        dst[2 * k] = layout_reader::float_word((float)(m.a * x + m.b * y + m.tx));
        dst[2 * k + 1] = layout_reader::float_word((float)(m.c * x + m.d * y + m.ty));
    }
}

// A gdstk polygon (one with properties, or a path's outline) through `xf`,
// once per copy its repetition makes.
void append_gdstk_polygon(layout_reader::BlockList& out, const Polygon& poly, const Affine2D& xf) {
    const uint64_t n = poly.point_array.count;
    if (n == 0 || n > UINT32_MAX / 2) return;
    Array<Vec2> offsets = {};
    if (poly.repetition.type != RepetitionType::None) poly.repetition.get_offsets(offsets);
    // gdstk's own apply_repetition skips the first offset, which is the
    // polygon itself; this mirrors it.
    const uint64_t copies = offsets.count > 0 ? offsets.count : 1;
    for (uint64_t c = 0; c < copies; c++) {
        Affine2D m = xf;
        if (c > 0) {
            const Vec2 d = xf.apply_linear(offsets[c]);
            m.tx += d.x;
            m.ty += d.y;
        }
        uint32_t* dst = out.append((uint32_t)n);
        for (uint64_t k = 0; k < n; k++) {
            const Vec2 w = m.apply_point(poly.point_array[k]);
            dst[2 * k] = layout_reader::float_word((float)w.x);
            dst[2 * k + 1] = layout_reader::float_word((float)w.y);
        }
    }
    offsets.clear();
}

// A cell's own geometry under `xf`, into `out`: its stored polygons, the
// polygons the Library kept for it, and its paths, each repetition expanded.
// On the cell's last visit its stored blocks are converted to world floats in
// place and moved over rather than copied, and everything else it held is
// freed: a flat layout's top cell is visited once, so its geometry exists
// once, never twice.
void emit_own_geometry(Cell* cell, const Affine2D& xf, WorldLayers& out) {
    bool last = false;
    auto visits = g_visits_left.find(cell);
    if (visits != g_visits_left.end()) {
        visits->second -= 1.0;
        last = visits->second < 0.5;
    }

    layout_reader::CellShapes* shapes = g_shapes ? g_shapes->find(cell) : nullptr;
    if (shapes) {
        const double f = g_shapes->factor;
        Affine2D m = xf;  // database units -> world
        m.a *= f;
        m.b *= f;
        m.c *= f;
        m.d *= f;
        std::vector<uint32_t> scratch;
        for (layout_reader::LayerShapes& layer : shapes->layers) {
            layout_reader::BlockList& dst = out[layer.tag].list;
            const size_t base = dst.blocks.size();
            if (last) {
                for (layout_reader::PolyBlock& b : layer.list.blocks) {
                    for (uint32_t k = 0; k < b.xy_used; k += 2) {
                        const double x = layout_reader::word_int(b.xy[k]);
                        const double y = layout_reader::word_int(b.xy[k + 1]);
                        b.xy[k] = layout_reader::float_word((float)(m.a * x + m.b * y + m.tx));
                        b.xy[k + 1] = layout_reader::float_word((float)(m.c * x + m.d * y + m.ty));
                    }
                    dst.adopt(std::move(b));
                }
            } else {
                for (const layout_reader::PolyBlock& b : layer.list.blocks) {
                    for (uint32_t k = 0; k < b.count; k++) {
                        append_transformed(dst, b.xy + 2 * b.begin(k), b.points(k), true, m);
                    }
                }
            }
            // Repeated polygons: every copy after the first, which is already
            // in place with the rest. A copy is its original moved by the
            // offset. On the last visit the original has just become world
            // floats in dst (the blocks keep their order), so the copy is that
            // shifted; otherwise it is the stored original through m, shifted.
            // Copied out first: appending can move dst's blocks.
            for (layout_reader::RepEntry& r : layer.reps) {
                const layout_reader::PolyBlock& src = last ? dst.blocks[base + r.block] : layer.list.blocks[r.block];
                const uint32_t n = src.points(r.index);
                scratch.assign(src.xy + 2 * src.begin(r.index), src.xy + 2 * src.begin(r.index) + 2 * n);
                Array<Vec2> offsets = {};
                r.repetition.get_offsets(offsets);
                for (uint64_t c = 1; c < offsets.count; c++) {
                    const Vec2 d = xf.apply_linear(offsets[c]);
                    Affine2D shift = last ? Affine2D{} : m;
                    shift.tx += d.x;
                    shift.ty += d.y;
                    append_transformed(dst, scratch.data(), n, !last, shift);
                }
                offsets.clear();
            }
            if (last) layer.clear();
        }
        if (last) g_shapes->cells.erase(cell);
    }

    for (uint64_t i = 0; i < cell->polygon_array.count; i++) {
        Polygon* poly = cell->polygon_array[i];
        append_gdstk_polygon(out[poly->tag].list, *poly, xf);
    }

    // Paths are built into polygons one at a time: to_polygons copies the
    // path's repetition onto each polygon it makes.
    Array<Polygon*> path_polygons = {};
    auto emit_path_polygons = [&]() {
        for (uint64_t k = 0; k < path_polygons.count; k++) {
            Polygon* poly = path_polygons[k];
            append_gdstk_polygon(out[poly->tag].list, *poly, xf);
            poly->clear();
            free_allocation(poly);
        }
        path_polygons.count = 0;
    };
    for (uint64_t i = 0; i < cell->flexpath_array.count; i++) {
        cell->flexpath_array[i]->to_polygons(false, 0, path_polygons);
        emit_path_polygons();
    }
    for (uint64_t i = 0; i < cell->robustpath_array.count; i++) {
        cell->robustpath_array[i]->to_polygons(false, 0, path_polygons);
        emit_path_polygons();
    }
    path_polygons.clear();

    if (last) {
        for (uint64_t i = 0; i < cell->polygon_array.count; i++) {
            cell->polygon_array[i]->clear();
            free_allocation(cell->polygon_array[i]);
        }
        cell->polygon_array.clear();
        for (uint64_t i = 0; i < cell->flexpath_array.count; i++) {
            cell->flexpath_array[i]->clear();
            free_allocation(cell->flexpath_array[i]);
        }
        cell->flexpath_array.clear();
        for (uint64_t i = 0; i < cell->robustpath_array.count; i++) {
            cell->robustpath_array[i]->clear();
            free_allocation(cell->robustpath_array[i]);
        }
        cell->robustpath_array.clear();
    }
}

// The whole subtree under `cell`, every reference and repetition expanded,
// in the frame `xf` maps from.
void flatten_subtree(Cell* cell, const Affine2D& xf, WorldLayers& out) {
    emit_own_geometry(cell, xf, out);
    for (uint64_t i = 0; i < cell->reference_array.count; i++) {
        Reference* ref = cell->reference_array[i];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        Vec2 zero = {0, 0};
        Array<Vec2> offsets = {};
        if (ref->repetition.type != RepetitionType::None) {
            ref->repetition.get_offsets(offsets);
        } else {
            offsets.count = 1;
            offsets.items = &zero;
        }
        for (uint64_t k = 0; k < offsets.count; k++) {
            flatten_subtree(ref->cell, compose_affine(xf, reference_placement(ref, offsets[k])), out);
        }
        if (ref->repetition.type != RepetitionType::None) offsets.clear();
    }
}

// Fully flattens cell's whole subtree into concrete polygons in the cell's
// own local frame (every reference and repetition expanded, no instancing) --
// the unit shape baked once per instanced cell. Any reuse *inside* this
// subtree is materialized here rather than sub-instanced, which keeps GPU
// instancing to a single level (an instanced cell's template may itself
// contain other instanced cells, but along any path collect_instanced stops
// at the outermost one -- see its comment -- so nothing is double-drawn).
void build_cell_template(Cell* cell, WorldLayers& out_by_layer) {
    flatten_subtree(cell, Affine2D{}, out_by_layer);
}

// Number of expanded instances of each cell across the whole rendered design
// -- i.e. how many times its own geometry would appear if the hierarchy were
// fully flattened. Used to decide which cells are worth GPU-instancing (see
// choose_instanced_cells): a cell placed thousands of times is; a cell placed
// once or twice isn't (instancing it would only add draw calls). Computed as
// a saturating double because the true count can overflow any integer for
// deep arrayed hierarchies -- and overflowing is itself a strong "instance
// this" signal, so saturation at the threshold is harmless.
constexpr double kInstanceCountCap = 1e18;

// Instancing is a trade, not a win: it saves the memory of every flattened
// copy of a cell and costs one draw call per (cell, layer) in every frame for
// the life of the view. Which way that trade goes is not a question of how
// often the cell is placed, which is what this used to decide on. A generated
// layout is thousands of distinct small cells each placed a dozen times, and
// instancing all of them saves a few megabytes while putting tens of thousands
// of draw calls in every frame -- measured at over 100ms a frame on a test
// chip whose geometry otherwise draws in one. The same chip flattened drew at
// the display's refresh rate and loaded three times faster.
//
// So the decision is made on what a cell would actually save: the polygons its
// extra copies would add if flattened (kInstanceThreshold), subject to a
// ceiling on how much flattening the design as a whole is allowed to add
// (kFlattenBudget), which is what keeps a library of individually-cheap cells
// from adding up to a design that no longer fits. A cell placed a hundred
// thousand times still instances on the first test; a thousand cells placed
// twelve times each still flatten unless together they blow the budget.
//
// Both are in polygon *points*, not polygons. Polygons is the unit the rest of
// this file counts in, but what flattening costs is proportional to vertices,
// and the two differ by two orders of magnitude between a via and a waveguide
// curve -- a budget in polygons would be a few hundred megabytes for one design
// and several gigabytes for another, on a 4 GB address space. A point costs
// roughly 40 bytes once uploaded: ~3 fill vertices from ear clipping at 8 bytes
// each, plus the outline vertex and the two index entries naming it. So the
// budget below is about 600 MB of flattened geometry, and the threshold is
// about 10 MB -- the point past which one cell is worth a draw call a frame.
constexpr double kInstanceThreshold = 250'000.0;
constexpr double kFlattenBudget = 15'000'000.0;

// The live value, so a test can pin the decision rather than having to carry a
// fixture big enough to cross a threshold measured in tens of thousands of
// polygons (see setInstanceThreshold). Set before a parse; read by
// choose_instanced_cells during it.
double g_instance_threshold = kInstanceThreshold;

// Placements below which a cell is never instanced whatever it holds: a draw
// call per frame is not worth saving two or three copies of anything, and the
// per-instance affine buffer would be most of what it saved.
constexpr double kInstanceMinPlacements = 8.0;

// Fills counts[C] = expanded instance count of C, via memoized recursion over
// the reference DAG (GDS references never form a cycle). roots are the cells
// rendered directly at top level (each contributes 1); every reference
// multiplies its target's count by the parent's count times the reference's
// repetition count.
double compute_instance_count(Cell* cell, const std::unordered_map<Cell*, double>& base_counts,
                              std::unordered_map<Cell*, double>& memo,
                              std::unordered_map<Cell*, int>& visiting);

double count_contributions_from_parents(Cell* cell, const std::unordered_map<Cell*, double>& base_counts,
                                         std::unordered_map<Cell*, double>& memo,
                                         std::unordered_map<Cell*, int>& visiting,
                                         const std::unordered_map<Cell*, std::vector<std::pair<Cell*, double>>>& preds) {
    double total = base_counts.count(cell) ? base_counts.at(cell) : 0.0;
    auto it = preds.find(cell);
    if (it != preds.end()) {
        for (const auto& pr : it->second) {
            double parent_count = compute_instance_count(pr.first, base_counts, memo, visiting);
            total += parent_count * pr.second;
            if (total >= kInstanceCountCap) return kInstanceCountCap;
        }
    }
    return total;
}

// preds is captured via a thread-local-ish shim below; see choose_instanced_cells.
const std::unordered_map<Cell*, std::vector<std::pair<Cell*, double>>>* g_preds_for_count = nullptr;

double compute_instance_count(Cell* cell, const std::unordered_map<Cell*, double>& base_counts,
                              std::unordered_map<Cell*, double>& memo,
                              std::unordered_map<Cell*, int>& visiting) {
    auto m = memo.find(cell);
    if (m != memo.end()) return m->second;
    // Guard against a malformed cyclic library (shouldn't happen in valid
    // GDS): treat a cell currently being computed as contributing nothing on
    // the back-edge rather than recursing forever.
    if (visiting[cell]) return 0.0;
    visiting[cell] = 1;
    double total = count_contributions_from_parents(cell, base_counts, memo, visiting, *g_preds_for_count);
    visiting[cell] = 0;
    memo[cell] = total;
    return total;
}

// A robust path's spine is parametric, so how many points it tessellates to is
// not known without tessellating it. This is the per-segment allowance used in
// its place -- only for the size estimate the instancing decision is made on,
// never for anything drawn.
constexpr double kRobustPathPointsPerSegment = 16.0;

// Points the cell's own geometry contributes, repetitions included. A path
// element becomes one polygon walking up one side of the spine and back down
// the other, so it costs two points per spine point.
double own_point_count(const Cell* cell) {
    double total = 0.0;
    if (g_shapes) {
        if (const layout_reader::CellShapes* shapes = g_shapes->find(cell)) {
            for (const layout_reader::LayerShapes& layer : shapes->layers) total += (double)layer.expanded_points();
        }
    }
    for (uint64_t i = 0; i < cell->polygon_array.count; i++) {
        const Polygon* poly = cell->polygon_array[i];
        uint64_t rep = poly->repetition.get_count();
        total += (double)poly->point_array.count * (rep > 0 ? (double)rep : 1.0);
    }
    for (uint64_t i = 0; i < cell->flexpath_array.count; i++) {
        const FlexPath* path = cell->flexpath_array[i];
        uint64_t rep = path->repetition.get_count();
        total += 2.0 * (double)path->spine.point_array.count * (double)path->num_elements *
                 (rep > 0 ? (double)rep : 1.0);
    }
    for (uint64_t i = 0; i < cell->robustpath_array.count; i++) {
        const RobustPath* path = cell->robustpath_array[i];
        uint64_t rep = path->repetition.get_count();
        total += 2.0 * (double)path->subpath_array.count * kRobustPathPointsPerSegment *
                 (double)path->num_elements * (rep > 0 ? (double)rep : 1.0);
    }
    return total;
}

// Points one fully flattened copy of the cell would hold -- its own plus every
// reference's, memoized down the reference DAG. Saturating for the same reason
// compute_instance_count is: a deep arrayed hierarchy overflows any integer,
// and a cell that large is one to instance whatever the exact figure.
double compute_subtree_points(Cell* cell, std::unordered_map<Cell*, double>& memo,
                              std::unordered_map<Cell*, int>& visiting) {
    auto it = memo.find(cell);
    if (it != memo.end()) return it->second;
    if (visiting[cell]) return 0.0;  // malformed cyclic library
    visiting[cell] = 1;
    double total = own_point_count(cell);
    for (uint64_t i = 0; i < cell->reference_array.count; i++) {
        Reference* ref = cell->reference_array[i];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        uint64_t rep_count = ref->repetition.get_count();
        double rep = rep_count > 0 ? (double)rep_count : 1.0;
        total += rep * compute_subtree_points(ref->cell, memo, visiting);
        if (total > kInstanceCountCap) { total = kInstanceCountCap; break; }
    }
    visiting[cell] = 0;
    memo[cell] = total;
    return total;
}

// Picks the set of cells to GPU-instance. Builds the reference DAG's reverse
// adjacency (child -> [(parent, repetition_count)]) once, evaluates
// compute_instance_count for every cell, and then spends the flatten budget on
// the cells that save the most by instancing -- see kInstanceThreshold.
std::unordered_map<Cell*, bool> choose_instanced_cells(Library& lib,
                                                       const std::unordered_map<Cell*, double>& base_counts) {
    std::unordered_map<Cell*, std::vector<std::pair<Cell*, double>>> preds;
    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        Cell* parent = lib.cell_array[i];
        for (uint64_t r = 0; r < parent->reference_array.count; r++) {
            Reference* ref = parent->reference_array[r];
            if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
            // get_count() returns 0 for a plain (non-arrayed) reference; that
            // reference still places one copy, so floor it at 1.
            uint64_t rep_count = ref->repetition.get_count();
            double rep = rep_count > 0 ? (double)rep_count : 1.0;
            preds[ref->cell].push_back({parent, rep});
        }
    }
    g_preds_for_count = &preds;

    std::unordered_map<Cell*, double> memo;
    std::unordered_map<Cell*, int> visiting;
    std::unordered_map<Cell*, bool> instanced;

    // What each cell would save by being instanced: the points its copies
    // beyond the first would add to the flattened geometry.
    struct Candidate {
        Cell* cell;
        double saving;
    };
    std::vector<Candidate> candidates;
    std::unordered_map<Cell*, double> point_memo;
    std::unordered_map<Cell*, int> point_visiting;
    // Extra points flattening every candidate would add, which is what the
    // budget below is spent against.
    double flatten_total = 0.0;

    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        Cell* cell = lib.cell_array[i];
        instanced[cell] = false;
        double count = compute_instance_count(cell, base_counts, memo, visiting);
        if (count < kInstanceMinPlacements) continue;
        double unit = compute_subtree_points(cell, point_memo, point_visiting);
        if (unit <= 0.0) continue;
        double saving = unit * (count - 1.0);
        candidates.push_back({cell, saving});
        flatten_total += saving;
    }

    // Biggest savers first, so a budget that runs out runs out on the cells it
    // matters least for.
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.saving > b.saving; });
    for (const Candidate& c : candidates) {
        if (c.saving < g_instance_threshold && flatten_total <= kFlattenBudget) continue;
        instanced[c.cell] = true;
        flatten_total -= c.saving;
    }

    g_preds_for_count = nullptr;
    return instanced;
}

// How many times the flatten reads each cell's own geometry, into
// g_visits_left: once for every time collect_instanced walks into it (S),
// plus once for every time an instanced cell's unit shape is built through it
// (T). S(c) is the cell's count as a root plus, unless c is instanced, its
// parents' S times their references' copies. A cell is a group -- one unit
// shape -- when it is instanced and some walked parent places it; T(c) is one
// for that plus its parents' T times copies. Doubles, saturating: a count
// past 2^53 is never brought to zero, so that cell is simply never consumed
// early.
void compute_visit_counts(Library& lib, const std::vector<Cell*>& roots,
                          const std::unordered_map<Cell*, bool>& instanced) {
    g_visits_left.clear();
    std::unordered_map<Cell*, std::vector<std::pair<Cell*, double>>> preds;
    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        Cell* parent = lib.cell_array[i];
        for (uint64_t r = 0; r < parent->reference_array.count; r++) {
            Reference* ref = parent->reference_array[r];
            if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
            const uint64_t rep_count = ref->repetition.get_count();
            preds[ref->cell].push_back({parent, rep_count > 0 ? (double)rep_count : 1.0});
        }
    }
    std::unordered_map<Cell*, double> base;
    for (Cell* root : roots) base[root] += 1.0;
    auto is_instanced = [&instanced](Cell* c) {
        auto it = instanced.find(c);
        return it != instanced.end() && it->second;
    };

    std::unordered_map<Cell*, double> s_memo, t_memo;
    std::unordered_map<Cell*, int> s_visiting, t_visiting;
    std::function<double(Cell*)> walked = [&](Cell* c) -> double {
        auto m = s_memo.find(c);
        if (m != s_memo.end()) return m->second;
        if (s_visiting[c]) return 0.0;  // malformed cyclic library
        s_visiting[c] = 1;
        double total = base.count(c) ? base[c] : 0.0;
        if (!is_instanced(c)) {
            auto it = preds.find(c);
            if (it != preds.end()) {
                for (const auto& pr : it->second) total = std::min(kInstanceCountCap, total + walked(pr.first) * pr.second);
            }
        }
        s_visiting[c] = 0;
        s_memo[c] = total;
        return total;
    };
    std::function<double(Cell*)> templated = [&](Cell* c) -> double {
        auto m = t_memo.find(c);
        if (m != t_memo.end()) return m->second;
        if (t_visiting[c]) return 0.0;
        t_visiting[c] = 1;
        double total = 0.0;
        bool placed_by_walked = false;
        auto it = preds.find(c);
        if (it != preds.end()) {
            for (const auto& pr : it->second) {
                if (walked(pr.first) > 0.0) placed_by_walked = true;
                total = std::min(kInstanceCountCap, total + templated(pr.first) * pr.second);
            }
        }
        if (is_instanced(c) && placed_by_walked) total = std::min(kInstanceCountCap, total + 1.0);
        t_visiting[c] = 0;
        t_memo[c] = total;
        return total;
    };
    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        Cell* c = lib.cell_array[i];
        const double visits = walked(c) + templated(c);
        // A count this large is not exact; leave the cell for the final free.
        g_visits_left[c] = visits >= 9.0e15 ? HUGE_VAL : visits;
    }
}

// Walks cell's reference tree under the accumulated transform `current`,
// splitting geometry into:
//   * by_layer_static -- plain per-layer polygons already in world space, for
//     cells not worth instancing (placed only a handful of times), same as a
//     full flatten would produce; and
//   * groups -- one InstanceGroupPolys per instanced cell (see `instanced`),
//     accumulating a per-instance affine each time that cell is placed.
// Descent stops at the first instanced cell on any path (its whole subtree is
// captured by its template, built separately), so no polygon is emitted
// twice. templates_needed collects which cells actually got instanced so the
// caller only builds templates for those. Labels are collected into `labels`
// the same way the static geometry is -- but only for cells this walk actually
// descends into; an instanced cell's labels are expanded per instance by the
// caller, since the walk stops there.
void collect_instanced(Cell* cell, const Affine2D& current,
                       const std::unordered_map<Cell*, bool>& instanced, WorldLayers& by_layer_static,
                       std::unordered_map<Cell*, InstanceGroupPolys>& groups, LabelSink& labels) {
    // This cell's own polygons/paths only; any repetition attached directly
    // to a polygon/path (a rarer feature distinct from a Reference's
    // repetition) is expanded, left as static geometry.
    emit_own_geometry(cell, current, by_layer_static);

    // This cell's own labels (depth=0, repetitions expanded exactly like the
    // polygons above), moved into world space. get_labels hands back copies,
    // so each one is freed here after its origin/text have been taken.
    Array<Label*> own_labels = {};
    cell->get_labels(true, 0, false, 0, own_labels);
    for (uint64_t i = 0; i < own_labels.count; i++) {
        Label* label = own_labels[i];
        Vec2 p = current.apply_point(label->origin);
        labels.add(label->tag, p.x, p.y, (uint8_t)label->anchor, label->text);
        label->clear();
        free_allocation(label);
    }
    own_labels.clear();

    for (uint64_t i = 0; i < cell->reference_array.count; i++) {
        Reference* ref = cell->reference_array[i];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;

        // One (0,0) offset for a plain reference, one per copy for an AREF.
        Vec2 zero = {0, 0};
        Array<Vec2> offsets = {};
        if (ref->repetition.type != RepetitionType::None) {
            ref->repetition.get_offsets(offsets);
        } else {
            offsets.count = 1;
            offsets.items = &zero;
        }

        auto it = instanced.find(ref->cell);
        bool is_instanced = it != instanced.end() && it->second;

        for (uint64_t k = 0; k < offsets.count; k++) {
            Affine2D placement = compose_affine(current, reference_placement(ref, offsets[k]));
            if (is_instanced) {
                groups[ref->cell].instances.push_back(placement);
            } else {
                collect_instanced(ref->cell, placement, instanced, by_layer_static, groups, labels);
            }
        }

        if (ref->repetition.type != RepetitionType::None) offsets.clear();
    }
}

// Fresh JS-owned Float32Array copied out of a wasm-heap vector. It doesn't
// alias wasm
// memory, so it's safe for a caller (e.g. the Worker script) to hold onto or
// postMessage-transfer after this call returns.
val to_float32_array(const std::vector<float>& data) {
    val array = val::global("Float32Array").new_(data.size());
    array.call<void>("set", typed_memory_view(data.size(), data.data()));
    return array;
}

val to_uint8_array(const std::vector<uint8_t>& data) {
    val array = val::global("Uint8Array").new_(data.size());
    array.call<void>("set", typed_memory_view(data.size(), data.data()));
    return array;
}

val to_uint32_array(const std::vector<uint32_t>& data) {
    val array = val::global("Uint32Array").new_(data.size());
    array.call<void>("set", typed_memory_view(data.size(), data.data()));
    return array;
}

// Fire-and-forget progress ping: self.postMessage in the Worker that runs
// parseGdsToLayers (the normal case), window.postMessage on the main thread
// otherwise. Workers deliver postMessage to the other thread as soon as it's
// called, not when the sender goes idle, so the listener sees these
// near-real-time even though this function is called from deep inside a
// single long synchronous C++ call.
void report_progress(const char* phase, uint64_t current, uint64_t total) {
    EM_ASM(
        {
            if (typeof postMessage === 'function') {
                postMessage({type : 'gdsProgress', phase : UTF8ToString($0), current : $1, total : $2});
            }
        },
        phase, (double)current, (double)total);
}

// ---- Cell hierarchy (the viewer's left-hand tree) ----
// Structure only: each cell's name, which cells it places, and where those
// placements land. No geometry crosses into JS here -- what gets drawn is
// still the flattened per-layer buffers, and the tree exists to navigate the
// design (click a cell, frame it) rather than to render it. Read off the
// Library before the flatten, since lib.free_all() takes the reference arrays
// with it.

// Ceiling on how many cells the tree describes. Every cell becomes a JS
// object carrying its own child list, so a machine-generated library with a
// million single-shape cells would spend more memory describing the design
// than drawing it -- and a tree that large is not something anyone browses.
// Past this the tree is dropped and the panel says why.
constexpr size_t kMaxHierarchyCells = 50000;

// Depth ceiling for the bbox recursion below. References form a DAG in any
// valid file and the memo makes even a wide one cheap; `visiting` catches a
// malformed file that closes a loop, and this catches a pathological but
// acyclic depth before the stack does.
constexpr int kMaxHierarchyDepth = 256;

// How many individual placements one tree row carries transforms for, so the
// viewer can outline each copy of a selected cell separately rather than
// drawing one box around the lot (see setCellHighlight). Past this the row
// carries none and falls back to the single spanning box: 40,000 dashed
// rectangles is not a picture of anything, and an *arbitrary 1,024 of them*
// would be a lie -- it would look like the cell is only in the part of the
// array we happened to keep.
constexpr uint64_t kMaxRowPlacements = 1024;

// ...and a library-wide ceiling on the same thing, since the per-row cap alone
// says nothing about how many rows there are. A generated library can hold tens
// of thousands of cells each placing several others hundreds of times, and this
// is per-placement data -- the one part of the tree that isn't bounded by the
// cell count. Rows built after the budget runs out fall back to the spanning
// box exactly as an over-cap row does.
constexpr uint64_t kMaxHierarchyPlacements = 200000;

// min > max means "nothing in it", the same sentinel parseGdsToLayers uses for
// the design bbox: an empty cell is a real thing in a layout (a placeholder,
// or one holding only references to empty cells) and has no box to frame.
struct HierBox {
    double min_x = HUGE_VAL, max_x = -HUGE_VAL, min_y = HUGE_VAL, max_y = -HUGE_VAL;

    bool valid() const { return min_x <= max_x; }

    void add(const Vec2& p) {
        min_x = std::min(min_x, p.x);
        max_x = std::max(max_x, p.x);
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }

    void add(const HierBox& other) {
        if (!other.valid()) return;
        add(Vec2{other.min_x, other.min_y});
        add(Vec2{other.max_x, other.max_y});
    }
};

val hier_box_to_val(const HierBox& box) {
    if (!box.valid()) return val::null();
    val out = val::object();
    out.set("minX", box.min_x);
    out.set("maxX", box.max_x);
    out.set("minY", box.min_y);
    out.set("maxY", box.max_y);
    return out;
}

// A box widened to cover every copy a repetition makes of it. Only the
// translation varies across the copies, so the box is slid to the repetition's
// extreme offsets -- get_extrema rather than get_offsets, because a single
// repetition can hold millions of copies and only its corners can move the
// box. A degenerate repetition (zero rows or columns) yields no extrema and so
// no box, matching a flatten that places nothing for it.
HierBox spread_repetition(const HierBox& box, const Repetition& repetition) {
    if (!box.valid() || repetition.type == RepetitionType::None) return box;

    Array<Vec2> extrema = {};
    repetition.get_extrema(extrema);
    HierBox out;
    for (uint64_t i = 0; i < extrema.count; i++) {
        out.add(Vec2{box.min_x + extrema[i].x, box.min_y + extrema[i].y});
        out.add(Vec2{box.max_x + extrema[i].x, box.max_y + extrema[i].y});
    }
    extrema.clear();
    return out;
}

// Extent of a cell's own geometry -- its polygons, paths and label origins,
// each spread over its own repetition if it has one, and nothing it references
// -- in the cell's own frame. Label origins count, matching how
// parseGdsToLayers frames the design: a cell holding only pin text still has a
// place to be.
//
// Deliberately walks the cell's arrays rather than calling get_polygons, whose
// result is a freshly allocated copy of every polygon: a flat top cell holds
// millions of them, and this runs *before* the flatten, so a second copy of the
// largest cell in the design is the last thing to spend the heap on.
HierBox own_geometry_box(Cell* cell) {
    HierBox box;

    // The stored polygons: their box as read, then each repeated one spread
    // over its repetition.
    if (const layout_reader::CellShapes* shapes = g_shapes ? g_shapes->find(cell) : nullptr) {
        const double f = g_shapes->factor;
        if (shapes->min_x <= shapes->max_x) {
            box.add(Vec2{shapes->min_x * f, shapes->min_y * f});
            box.add(Vec2{shapes->max_x * f, shapes->max_y * f});
        }
        for (const layout_reader::LayerShapes& layer : shapes->layers) {
            for (const layout_reader::RepEntry& r : layer.reps) {
                const layout_reader::PolyBlock& b = layer.list.blocks[r.block];
                HierBox shape;
                for (uint32_t k = b.begin(r.index); k < b.end(r.index); k++) {
                    shape.add(Vec2{layout_reader::word_int(b.xy[2 * k]) * f, layout_reader::word_int(b.xy[2 * k + 1]) * f});
                }
                box.add(spread_repetition(shape, r.repetition));
            }
        }
    }

    for (uint64_t i = 0; i < cell->polygon_array.count; i++) {
        Polygon* poly = cell->polygon_array[i];
        HierBox shape;
        for (uint64_t k = 0; k < poly->point_array.count; k++) shape.add(poly->point_array[k]);
        box.add(spread_repetition(shape, poly->repetition));
    }

    for (uint64_t i = 0; i < cell->label_array.count; i++) {
        Label* label = cell->label_array[i];
        HierBox origin;
        origin.add(label->origin);
        box.add(spread_repetition(origin, label->repetition));
    }

    // Paths are the one thing that has to be built to be measured -- gdstk
    // gives them no bounding box of their own -- so each is converted on its
    // own and freed before the next, which holds this to one path's worth of
    // polygons rather than the whole cell's. to_polygons copies the path's
    // repetition onto each polygon it produces, which is what spreads it here.
    Array<Polygon*> path_polygons = {};
    auto measure_path_polygons = [&box, &path_polygons]() {
        for (uint64_t k = 0; k < path_polygons.count; k++) {
            Polygon* poly = path_polygons[k];
            HierBox shape;
            for (uint64_t p = 0; p < poly->point_array.count; p++) shape.add(poly->point_array[p]);
            box.add(spread_repetition(shape, poly->repetition));
            poly->clear();
            free_allocation(poly);
        }
        path_polygons.count = 0;
    };
    for (uint64_t i = 0; i < cell->flexpath_array.count; i++) {
        cell->flexpath_array[i]->to_polygons(false, 0, path_polygons);
        measure_path_polygons();
    }
    for (uint64_t i = 0; i < cell->robustpath_array.count; i++) {
        cell->robustpath_array[i]->to_polygons(false, 0, path_polygons);
        measure_path_polygons();
    }
    path_polygons.clear();

    return box;
}

// Where one reference puts its target, in the *parent's* frame, covering every
// copy of an arrayed reference. Mapping the target's box (rather than its real
// outline) through a non-90° rotation over-estimates, which is harmless for
// framing a camera on it.
HierBox placed_box(const Reference* ref, const HierBox& target) {
    if (!target.valid()) return HierBox{};

    // The linear part -- magnification, mirror, rotation -- is shared by every
    // copy; the origin and the repetition only translate.
    Affine2D linear = reference_linear_transform(ref);
    HierBox mapped;
    const Vec2 corners[4] = {{target.min_x, target.min_y},
                             {target.max_x, target.min_y},
                             {target.min_x, target.max_y},
                             {target.max_x, target.max_y}};
    for (const Vec2& corner : corners) mapped.add(linear.apply_linear(corner));

    HierBox placed;
    placed.add(Vec2{mapped.min_x + ref->origin.x, mapped.min_y + ref->origin.y});
    placed.add(Vec2{mapped.max_x + ref->origin.x, mapped.max_y + ref->origin.y});
    return spread_repetition(placed, ref->repetition);
}

// Full extent of a cell -- its own geometry plus everything it places,
// recursively -- in its own frame. Memoized per cell, so a cell shared by a
// thousand parents is measured once.
HierBox cell_box(Cell* cell, std::unordered_map<Cell*, HierBox>& memo, std::unordered_map<Cell*, bool>& visiting,
                 int depth) {
    auto found = memo.find(cell);
    if (found != memo.end()) return found->second;
    if (depth >= kMaxHierarchyDepth || visiting[cell]) return HierBox{};

    visiting[cell] = true;
    HierBox box = own_geometry_box(cell);
    for (uint64_t i = 0; i < cell->reference_array.count; i++) {
        Reference* ref = cell->reference_array[i];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        box.add(placed_box(ref, cell_box(ref->cell, memo, visiting, depth + 1)));
    }
    visiting[cell] = false;

    memo[cell] = box;
    return box;
}

// One row of the tree's child list: every reference from a parent cell to the
// same target collapsed into a single entry. That's what keeps this a *cell*
// tree -- a memory cell placed 40k times is one row saying "×40000", not 40k
// rows -- and it means the entry needs several boxes' worth of information:
// `box` spans all those placements (what clicking the row frames), `first` is
// the transform of the first one alone (what a deeper node composes onto, so
// expanding a repeated cell follows one copy of it), and `placements` holds
// every placement's transform (6 doubles each, laid out like Affine2D) so the
// viewer can outline the copies one by one instead of drawing a box around all
// of them. Over kMaxRowPlacements copies -- or once the library-wide budget is
// spent -- `placements` is emptied and `capped` set: half an array's worth of
// outlines would misrepresent where the cell actually is, so the row goes back
// to the single spanning box.
struct HierChild {
    double count = 0;
    HierBox box;
    Affine2D first;
    bool have_first = false;
    std::vector<double> placements;
    bool capped = false;
    // The references' property lists, each distinct one once with how many
    // copies carry it (see property_json.hpp). A reference with none counts
    // under the empty string. Past kMaxPropertyGroups distinct lists the rest
    // are only counted, in `ungrouped`.
    std::vector<std::pair<std::string, double>> property_groups;
    double ungrouped = 0;
};

constexpr size_t kMaxPropertyGroups = 200;

void add_property_group(HierChild& child, const Property* properties, double copies) {
    std::string encoded = property_json::encode(properties);
    for (auto& group : child.property_groups) {
        if (group.first == encoded) {
            group.second += copies;
            return;
        }
    }
    if (child.property_groups.size() >= kMaxPropertyGroups) {
        child.ungrouped += copies;
        return;
    }
    child.property_groups.emplace_back(std::move(encoded), copies);
}

// Placement transforms go over as a Float64Array rather than a plain array of
// objects: it's one bulk copy instead of thousands of JS property writes, and
// float32 would quantize a translation on a full-reticle coordinate (~1e5 µm)
// to about 10nm, which is visible as a nudged outline on a small cell.
val to_float64_array(const std::vector<double>& data) {
    val array = val::global("Float64Array").new_(data.size());
    array.call<void>("set", typed_memory_view(data.size(), data.data()));
    return array;
}

val hier_xform_to_val(const Affine2D& t) {
    val out = val::array();
    out.call<void>("push", t.a);
    out.call<void>("push", t.b);
    out.call<void>("push", t.c);
    out.call<void>("push", t.d);
    out.call<void>("push", t.tx);
    out.call<void>("push", t.ty);
    return out;
}

// The name a layout gives a reference: the string in its property 0, which
// is where the common Python layout tools store an instance's name, in GDSII
// and OASIS alike. "" for none.
std::string instance_name_of(const Property* props) {
    for (const Property* p = props; p; p = p->next) {
        if (!p->name || strcmp(p->name, "S_GDS_PROPERTY") != 0) continue;
        const PropertyValue* attr = p->value;
        if (!attr || attr->type != PropertyType::UnsignedInteger || attr->unsigned_integer != 0) continue;
        const PropertyValue* text = attr->next;
        if (!text || text->type != PropertyType::String) continue;
        std::string name((const char*)text->bytes, text->count);
        while (!name.empty() && name.back() == '\0') name.pop_back();
        return name;
    }
    return "";
}

// Placements a cell's connectivity matches at most; past it the cell's
// netlist lists no connections (see netlist::encode's `truncated`).
constexpr size_t kMaxNetlistInstances = 5000;

// A cell's connectivity from its placements' ports (see netlist.hpp), as
// JSON, or "" when none of its placements has ports.
std::string cell_netlist(Cell* cell, const std::unordered_map<Cell*, std::vector<netlist::Port>>& net_ports,
                         const std::unordered_map<Cell*, int>& cell_index,
                         const std::unordered_map<Cell*, HierBox>& boxes, double tolerance) {
    std::vector<netlist::Instance> instances;
    bool truncated = false;
    for (uint64_t r = 0; r < cell->reference_array.count && !truncated; r++) {
        Reference* ref = cell->reference_array[r];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        auto ports = net_ports.find(ref->cell);
        auto index = cell_index.find(ref->cell);
        if (ports == net_ports.end() || index == cell_index.end()) continue;
        const uint64_t count = ref->repetition.get_count();
        if (count == 0 && ref->repetition.type != RepetitionType::None) continue;
        if (instances.size() + std::max<uint64_t>(count, 1) > kMaxNetlistInstances) {
            truncated = true;
            break;
        }
        Vec2 zero = {0, 0};
        Array<Vec2> offsets = {};
        if (ref->repetition.type != RepetitionType::None) {
            ref->repetition.get_offsets(offsets);
        } else {
            offsets.count = 1;
            offsets.items = &zero;
        }
        const std::string name = instance_name_of(ref->properties);
        auto child_box = boxes.find(ref->cell);
        for (uint64_t k = 0; k < offsets.count; k++) {
            const Affine2D t = reference_placement(ref, offsets[k]);
            netlist::Instance inst;
            inst.cell = index->second;
            // An array's copies share the reference's name: [col,row] or
            // [k] in the viewer tells them apart.
            inst.name = name;
            const double xform[6] = {t.a, t.b, t.c, t.d, t.tx, t.ty};
            std::copy(xform, xform + 6, inst.xform);
            if (child_box != boxes.end() && child_box->second.valid()) {
                const HierBox& b = child_box->second;
                HierBox placed;
                placed.add(t.apply_point({b.min_x, b.min_y}));
                placed.add(t.apply_point({b.max_x, b.min_y}));
                placed.add(t.apply_point({b.max_x, b.max_y}));
                placed.add(t.apply_point({b.min_x, b.max_y}));
                inst.box[0] = placed.min_x;
                inst.box[1] = placed.min_y;
                inst.box[2] = placed.max_x;
                inst.box[3] = placed.max_y;
            }
            inst.ports = &ports->second;
            instances.push_back(std::move(inst));
        }
        if (ref->repetition.type != RepetitionType::None) offsets.clear();
    }
    if (instances.empty()) return "";
    auto own = net_ports.find(cell);
    const std::vector<netlist::Port>* own_ports = own != net_ports.end() ? &own->second : nullptr;
    netlist::Result result;
    if (!truncated) result = netlist::connect(instances, own_ports, tolerance);
    return netlist::encode(instances, own_ports, result, truncated);
}

// Builds the whole tree payload: a flat cells[] array (children reference each
// other by index into it, so a shared cell is described once however many
// parents place it) plus the indices of the cells rendered at top level.
val build_hierarchy(Library& lib, const std::vector<Cell*>& roots, const kfactory_ports::CellPorts& ports) {
    val out = val::object();
    out.set("cellCount", (double)lib.cell_array.count);
    out.set("cells", val::array());
    out.set("roots", val::array());
    // How many ports the file's kfactory metadata declared across all cells
    // (each counted once, not per placement), and whether there was any such
    // metadata at all -- "no ports" and "not a gdsfactory file" differ.
    out.set("portCount", (double)ports.port_count);
    out.set("kfactory", ports.present);
    // The library record itself: what the details view shows for the file.
    // `properties` is a JSON string (see property_json.hpp), absent when none.
    {
        val library = val::object();
        library.set("name", std::string(lib.name ? lib.name : ""));
        library.set("unit", lib.unit);
        library.set("precision", lib.precision);
        std::string properties = property_json::encode(lib.properties);
        if (!properties.empty()) library.set("properties", properties);
        out.set("library", library);
    }

    if (lib.cell_array.count > kMaxHierarchyCells) {
        out.set("omitted", true);
        return out;
    }
    out.set("omitted", false);

    std::unordered_map<Cell*, int> cell_index;
    cell_index.reserve(lib.cell_array.count * 2);
    for (uint64_t i = 0; i < lib.cell_array.count; i++) cell_index[lib.cell_array[i]] = (int)i;

    // Every cell's extent, bottom-up over the shared memo -- one pass over the
    // library's own (unflattened) geometry, so this costs a fraction of the
    // flatten that follows. Progress is reported in ~100 steps rather than per
    // cell: each report is a postMessage, and 50k of them cost more than the
    // work they describe.
    std::unordered_map<Cell*, HierBox> boxes;
    std::unordered_map<Cell*, bool> visiting;
    uint64_t report_every = lib.cell_array.count / 100 + 1;
    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        cell_box(lib.cell_array[i], boxes, visiting, 0);
        if ((i + 1) % report_every == 0) report_progress("hierarchy", i + 1, lib.cell_array.count);
    }
    report_progress("hierarchy", lib.cell_array.count, lib.cell_array.count);

    // Library-wide placement-transform budget, spent by the rows below in the
    // order the cells appear in the file (see kMaxHierarchyPlacements).
    uint64_t placements_left = kMaxHierarchyPlacements;

    // Every annotated cell's ports as the connectivity reads them, and how
    // close two ports have to be to meet: a database unit and a half.
    std::unordered_map<Cell*, std::vector<netlist::Port>> net_ports;
    for (const auto& [port_cell, defs] : ports.by_cell) {
        std::vector<netlist::Port>& list = net_ports[const_cast<Cell*>(port_cell)];
        for (const kfactory_ports::PortDef& d : defs) {
            list.push_back({d.name, d.type, d.x, d.y, d.angle_deg, d.width});
        }
    }
    const double net_tolerance = lib.unit > 0.0 ? 1.5 * lib.precision / lib.unit : 1.5e-3;

    val cells = val::array();
    for (uint64_t i = 0; i < lib.cell_array.count; i++) {
        Cell* cell = lib.cell_array[i];

        // Collapse this cell's references per target, keeping first-encounter
        // order so the tree reads in the order the file placed things.
        std::vector<Cell*> child_order;
        std::unordered_map<Cell*, HierChild> children;
        for (uint64_t r = 0; r < cell->reference_array.count; r++) {
            Reference* ref = cell->reference_array[r];
            if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
            if (cell_index.find(ref->cell) == cell_index.end()) continue;
            // get_count() is 0 for a plain reference, which still places one
            // copy (and 0 for a degenerate 0-column array, which places none
            // -- the flatten skips those too, so skip them here).
            uint64_t rep_count = ref->repetition.get_count();
            if (rep_count == 0 && ref->repetition.type != RepetitionType::None) continue;

            auto found = children.find(ref->cell);
            if (found == children.end()) {
                child_order.push_back(ref->cell);
                found = children.emplace(ref->cell, HierChild{}).first;
            }
            HierChild& child = found->second;
            uint64_t places = rep_count > 0 ? rep_count : 1;
            child.count += (double)places;
            add_property_group(child, ref->properties, (double)places);
            child.box.add(placed_box(ref, boxes[ref->cell]));
            if (!child.have_first) {
                // A repetition's first copy is always its (0,0) offset (see
                // get_offsets), so the first placement is the reference's own
                // transform.
                child.first = reference_placement(ref, Vec2{0, 0});
                child.have_first = true;
            }

            // One transform per copy, for the viewer's per-placement outlines.
            // Both ceilings are checked *before* get_offsets, which materializes
            // the whole offset array: a single AREF can hold millions of copies,
            // and the point of the caps is not to build that list at all.
            if (child.capped) continue;
            uint64_t held = (uint64_t)(child.placements.size() / 6);
            if (held + places > kMaxRowPlacements || places > placements_left) {
                child.capped = true;
                placements_left += held;  // hand the row's share back
                child.placements.clear();
                child.placements.shrink_to_fit();
                continue;
            }
            placements_left -= places;
            child.placements.reserve(child.placements.size() + places * 6);

            Vec2 zero = {0, 0};
            Array<Vec2> offsets = {};
            if (ref->repetition.type != RepetitionType::None) {
                ref->repetition.get_offsets(offsets);
            } else {
                // Borrowed storage for the single-copy case -- cleared below
                // only in the repetition branch, exactly as collect_instanced
                // does it.
                offsets.count = 1;
                offsets.items = &zero;
            }
            for (uint64_t k = 0; k < offsets.count; k++) {
                Affine2D t = reference_placement(ref, offsets[k]);
                const double v[6] = {t.a, t.b, t.c, t.d, t.tx, t.ty};
                child.placements.insert(child.placements.end(), v, v + 6);
            }
            if (ref->repetition.type != RepetitionType::None) offsets.clear();
        }

        val refs = val::array();
        for (Cell* child_cell : child_order) {
            const HierChild& child = children[child_cell];
            val entry = val::object();
            entry.set("cell", cell_index[child_cell]);
            entry.set("count", child.count);
            entry.set("bbox", hier_box_to_val(child.box));
            entry.set("xform", hier_xform_to_val(child.first));
            // Null rather than an empty array when capped, so the viewer's test
            // is "did I get the placements or not" and can't half-succeed. A row
            // with a single placement carries none either: `box` already *is*
            // that placement's box, so an array saying the same thing would be
            // one more object per row of the tree for nothing.
            bool one_placement = child.count <= 1.0;
            entry.set("placements", (child.placements.empty() || one_placement)
                                        ? val::null()
                                        : to_float64_array(child.placements));
            // Only when some reference has properties, so the ordinary row
            // carries nothing extra.
            const bool any_properties =
                child.ungrouped > 0 || child.property_groups.size() > 1 ||
                (child.property_groups.size() == 1 && !child.property_groups[0].first.empty());
            if (any_properties) {
                val groups = val::array();
                for (const auto& group : child.property_groups) {
                    val g = val::object();
                    g.set("properties", group.first);
                    g.set("count", group.second);
                    groups.call<void>("push", g);
                }
                entry.set("propertyGroups", groups);
                if (child.ungrouped > 0) entry.set("ungroupedCount", child.ungrouped);
            }
            refs.call<void>("push", entry);
        }

        val cell_entry = val::object();
        cell_entry.set("name", std::string(cell->name ? cell->name : ""));
        // Own elements only -- the tree shows what each cell contributes
        // itself, with its children listed right below it.
        const layout_reader::CellShapes* stored = g_shapes ? g_shapes->find(cell) : nullptr;
        cell_entry.set("polygons", (double)(cell->polygon_array.count + cell->flexpath_array.count +
                                            cell->robustpath_array.count + (stored ? stored->polygons : 0)));
        cell_entry.set("labels", (double)cell->label_array.count);
        cell_entry.set("bbox", hier_box_to_val(boxes[cell]));
        cell_entry.set("refs", refs);
        {
            std::string properties = property_json::encode(cell->properties);
            if (!properties.empty()) cell_entry.set("properties", properties);
        }
        // The cell's own ports in its own frame, when kfactory declared any:
        // what the panel lists for a top cell, and what a host can read to
        // know where a component connects. Absent (not empty) otherwise, so
        // the entry costs nothing for the ordinary cell.
        auto cell_ports = ports.by_cell.find(cell);
        if (cell_ports != ports.by_cell.end()) {
            val port_list = val::array();
            for (const kfactory_ports::PortDef& p : cell_ports->second) {
                val entry = val::object();
                entry.set("name", p.name);
                entry.set("type", p.type);
                entry.set("x", p.x);
                entry.set("y", p.y);
                entry.set("angle", p.angle_deg);
                entry.set("width", p.width);
                entry.set("layer", p.layer);
                entry.set("datatype", p.datatype);
                port_list.call<void>("push", entry);
            }
            cell_entry.set("ports", port_list);
        }
        // How its placements connect, from where their ports meet (see
        // netlist.hpp): JSON, and only on a cell whose placements have ports.
        if (!net_ports.empty() && !gds_common::is_metadata_cell(cell)) {
            std::string net = cell_netlist(cell, net_ports, cell_index, boxes, net_tolerance);
            if (!net.empty()) cell_entry.set("netlist", net);
        }
        cells.call<void>("push", cell_entry);
    }

    val root_indices = val::array();
    for (Cell* root : roots) {
        auto found = cell_index.find(root);
        if (found != cell_index.end()) root_indices.call<void>("push", found->second);
    }

    out.set("cells", cells);
    out.set("roots", root_indices);
    return out;
}

// ---- World-space ports ------------------------------------------------------
// Every placement of every port, for the overlay (see g_ports in the renderer
// half). Walks the reference DAG from the roots carrying the composed
// transform, exactly as the flatten does, but only into subtrees that have a
// port somewhere below them -- a fill cell arrayed a million times has none,
// and skipping it is what keeps this a fraction of the flatten's cost.
//
// The top cells' own ports come first, [0, topCount): they are the design's
// interface, drawn at every zoom, where the rest are drawn only close in (see
// draw_ports).
//
// Bounded by kMaxWorldPorts. The placements are counted before any is
// expanded, and past the bound the walk keeps every Nth one instead of
// stopping partway (`capped`, `stride`), so a sample covers the whole die
// rather than whichever blocks the walk reached first.
constexpr uint64_t kMaxWorldPorts = 1000000;
// kMaxWorldPorts unless a test lowered it (see setMaxWorldPorts).
uint64_t g_max_world_ports = kMaxWorldPorts;

struct WorldPortSink {
    std::vector<float> xydw;          // x, y, dx, dy, width per port
    std::vector<uint32_t> type;       // index into type_names
    std::string name_chars;
    std::vector<uint32_t> name_offsets{0};
    std::vector<std::string> type_names;
    std::unordered_map<std::string, uint32_t> type_index;
    uint64_t count = 0;
    uint64_t top_count = 0;
    // Nested placements walked so far, kept or not, and the keep interval.
    uint64_t seen = 0;
    uint64_t stride = 1;

    uint32_t type_for(const std::string& t) {
        auto found = type_index.find(t);
        if (found != type_index.end()) return found->second;
        uint32_t idx = (uint32_t)type_names.size();
        type_names.push_back(t);
        type_index[t] = idx;
        return idx;
    }

    // Whether a run of n nested placements starting at `seen` holds a kept one.
    bool run_has_keep(uint64_t n) const {
        if (n == 0) return false;
        if (stride == 1) return true;
        return seen % stride == 0 || seen / stride != (seen + n - 1) / stride;
    }
};

// Port placements in a cell and everything below it, saturating well short of
// overflow. Memoized per cell; a reference cycle counts as zero.
uint64_t world_port_count(Cell* cell, const kfactory_ports::CellPorts& ports,
                          std::unordered_map<Cell*, uint64_t>& memo, int depth) {
    constexpr uint64_t kSaturate = (uint64_t)1 << 60;
    auto found = memo.find(cell);
    if (found != memo.end()) return found->second;
    memo[cell] = 0;
    if (depth > 64) return 0;
    uint64_t n = 0;
    auto own = ports.by_cell.find(cell);
    if (own != ports.by_cell.end()) n = own->second.size();
    for (uint64_t r = 0; r < cell->reference_array.count && n < kSaturate; r++) {
        Reference* ref = cell->reference_array[r];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        uint64_t child = world_port_count(ref->cell, ports, memo, depth + 1);
        if (child == 0) continue;
        uint64_t placements = ref->repetition.type != RepetitionType::None ? ref->repetition.get_count() : 1;
        n += (placements > kSaturate / child) ? kSaturate : placements * child;
    }
    n = std::min(n, kSaturate);
    memo[cell] = n;
    return n;
}

void emit_world_ports(const std::vector<kfactory_ports::PortDef>& defs, const Affine2D& current,
                      WorldPortSink& sink, bool sampled) {
    for (const kfactory_ports::PortDef& p : defs) {
        if (sampled) {
            bool keep = sink.seen % sink.stride == 0;
            sink.seen++;
            if (!keep) continue;
        }
        Vec2 pos = current.apply_point({p.x, p.y});
        double a = p.angle_deg * M_PI / 180.0;
        Vec2 dir = current.apply_linear({cos(a), sin(a)});
        double len = sqrt(dir.x * dir.x + dir.y * dir.y);
        if (len > 0) {
            dir.x /= len;
            dir.y /= len;
        } else {
            dir = {1, 0};
        }
        // The width is a length across the port; a magnified placement
        // scales it by however much it stretches that direction.
        Vec2 across = current.apply_linear({-sin(a), cos(a)});
        double width = p.width * sqrt(across.x * across.x + across.y * across.y);
        sink.xydw.push_back((float)pos.x);
        sink.xydw.push_back((float)pos.y);
        sink.xydw.push_back((float)dir.x);
        sink.xydw.push_back((float)dir.y);
        sink.xydw.push_back((float)width);
        sink.type.push_back(sink.type_for(p.type));
        sink.name_chars += p.name;
        sink.name_offsets.push_back((uint32_t)sink.name_chars.size());
        sink.count++;
    }
}

// The ports of the cells `cell` places, through every placement (not the
// cell's own -- the caller emits those).
void collect_nested_ports(Cell* cell, const Affine2D& current, const kfactory_ports::CellPorts& ports,
                          std::unordered_map<Cell*, uint64_t>& counts, WorldPortSink& sink, int depth) {
    if (depth > 64) return;
    for (uint64_t r = 0; r < cell->reference_array.count; r++) {
        Reference* ref = cell->reference_array[r];
        if (ref->type != ReferenceType::Cell || ref->cell == nullptr) continue;
        uint64_t n = world_port_count(ref->cell, ports, counts, depth + 1);
        if (n == 0) continue;
        auto own = ports.by_cell.find(ref->cell);
        Vec2 zero = {0, 0};
        Array<Vec2> offsets = {};
        if (ref->repetition.type != RepetitionType::None) {
            ref->repetition.get_offsets(offsets);
        } else {
            offsets.count = 1;
            offsets.items = &zero;
        }
        for (uint64_t k = 0; k < offsets.count; k++) {
            // A placement none of whose ports would be kept is skipped whole.
            if (!sink.run_has_keep(n)) {
                sink.seen += n;
                continue;
            }
            Affine2D placed = compose_affine(current, reference_placement(ref, offsets[k]));
            if (own != ports.by_cell.end()) emit_world_ports(own->second, placed, sink, true);
            collect_nested_ports(ref->cell, placed, ports, counts, sink, depth + 1);
        }
        if (ref->repetition.type != RepetitionType::None) offsets.clear();
    }
}

val collect_world_ports(const std::vector<Cell*>& roots, const kfactory_ports::CellPorts& ports) {
    WorldPortSink sink;
    uint64_t total = 0;
    if (ports.port_count > 0) {
        std::unordered_map<Cell*, uint64_t> counts;
        uint64_t top = 0;
        for (Cell* root : roots) {
            auto own = ports.by_cell.find(root);
            if (own != ports.by_cell.end()) top += own->second.size();
            total += world_port_count(root, ports, counts, 0);
        }
        uint64_t nested = total - top;
        uint64_t budget = g_max_world_ports > top ? g_max_world_ports - top : 1;
        sink.stride = nested > budget ? (nested + budget - 1) / budget : 1;
        for (Cell* root : roots) {
            auto own = ports.by_cell.find(root);
            if (own != ports.by_cell.end()) emit_world_ports(own->second, Affine2D{}, sink, false);
        }
        sink.top_count = sink.count;
        for (Cell* root : roots) collect_nested_ports(root, Affine2D{}, ports, counts, sink, 0);
    }
    val out = val::object();
    out.set("count", (double)sink.count);
    out.set("topCount", (double)sink.top_count);
    out.set("total", (double)total);
    out.set("stride", (double)sink.stride);
    out.set("capped", sink.stride > 1);
    out.set("xydw", to_float32_array(sink.xydw));
    out.set("type", to_uint32_array(sink.type));
    std::vector<uint8_t> chars(sink.name_chars.begin(), sink.name_chars.end());
    out.set("nameChars", to_uint8_array(chars));
    out.set("nameOffsets", to_uint32_array(sink.name_offsets));
    val type_names = val::array();
    for (const std::string& t : sink.type_names) type_names.call<void>("push", t);
    out.set("typeNames", type_names);
    return out;
}

bool on_mousedown(int /*eventType*/, const EmscriptenMouseEvent* e, void* /*userData*/) {
    // The right button opens the canvas menu (see the contextmenu handler in
    // viewer.js) and does nothing else: without this it would also arm a pan,
    // and in measure mode it would drop a ruler point under the menu that just
    // appeared. Not consumed (false) -- the browser still has to raise the
    // contextmenu event that the menu is listening for.
    if (e->button == 2) return false;
    if (g_measure_mode) {
        // Click-click measurement: first click anchors the start point (the
        // line then tracks the cursor via on_mousemove), second click finishes
        // the ruler into g_measurements. A further click starts another one --
        // the finished ones stay up.
        float wx, wy;
        resolve_measure_point(e, g_measure_pending, wx, wy);
        if (!g_measure_pending) {
            g_measure_x0 = wx;
            g_measure_y0 = wy;
            g_measure_x1 = wx;
            g_measure_y1 = wy;
            g_measure_pending = true;
        } else {
            g_measurements.push_back({g_measure_x0, g_measure_y0, wx, wy});
            g_measure_pending = false;
        }
        request_redraw();
        return true;
    }
    g_dragging = true;
    g_last_mouse_x = e->clientX;
    g_last_mouse_y = e->clientY;
    return true;
}

bool on_mousemove(int /*eventType*/, const EmscriptenMouseEvent* e, void* /*userData*/) {
    g_cursor_x = (float)e->targetX;
    g_cursor_y = (float)e->targetY;
    g_cursor_inside = true;
    update_coord_readout();
    // In measure mode the cursor is always aiming at something, whether or not
    // a ruler is half-placed: resolving the point every move is what puts the
    // snap indicator under the cursor before the first click rather than after
    // it. Dragging never pans here -- on_mousedown doesn't arm it in this mode.
    if (g_measure_mode) {
        float wx, wy;
        resolve_measure_point(e, g_measure_pending, wx, wy);
        if (g_measure_pending) {
            g_measure_x1 = wx;
            g_measure_y1 = wy;
        }
        request_redraw();
        return true;
    }
    if (!g_dragging) return false;
    int dx = e->clientX - g_last_mouse_x;
    int dy = e->clientY - g_last_mouse_y;
    g_pan_x -= dx / g_zoom;
    g_pan_y += dy / g_zoom;
    clamp_pan();
    g_last_mouse_x = e->clientX;
    g_last_mouse_y = e->clientY;
    request_redraw();
    return true;
}

bool on_mouseup(int /*eventType*/, const EmscriptenMouseEvent* /*e*/, void* /*userData*/) {
    g_dragging = false;
    return true;
}

// The pointer readout is only true while the pointer is over the canvas --
// leaving it would otherwise freeze the last coordinate on screen as if it were
// still live.
bool on_mouseleave(int /*eventType*/, const EmscriptenMouseEvent* /*e*/, void* /*userData*/) {
    g_cursor_inside = false;
    update_coord_readout();
    return false;
}

// How much one wheel notch -- one detent of a stepped mouse wheel -- zooms.
constexpr double kZoomPerNotch = 1.10;

// What one notch is worth in each of the units a wheel event can report in.
// 100 pixels and 3 lines per notch are the de facto conventions browsers
// follow; a page is taken as a notch on its own.
constexpr double kPixelsPerNotch = 100.0;
constexpr double kLinesPerNotch = 3.0;

// Ceiling on one event's worth of notches. Free-spinning wheels and momentum
// scrolling can deliver a single delta worth many of them, and without a cap
// one stray event crosses decades of zoom in a frame.
constexpr double kMaxNotchesPerEvent = 4.0;

// Applies a new zoom while holding still whatever the world point under a
// given canvas pixel is, which is what makes a zoom happen where it was asked
// for rather than at the middle of the screen. That point (computed from the
// vertex shader's inverse -- see kVertexShaderSrc) is solved back into the pan
// that keeps it under the same pixel. The wheel zooms with it; so does the
// touch pinch, from JS, by way of getCamera/setCamera (see viewer.js).
void zoom_about_canvas_point(float new_zoom, float target_x, float target_y) {
    float old_zoom = g_zoom;
    if (new_zoom == old_zoom) return;
    float px = target_x - (float)g_canvas_width * 0.5f;
    float py = (float)g_canvas_height * 0.5f - target_y;
    float world_x = g_pan_x + px / old_zoom;
    float world_y = g_pan_y + py / old_zoom;
    g_zoom = new_zoom;
    g_pan_x = world_x - px / new_zoom;
    g_pan_y = world_y - py / new_zoom;
    clamp_pan();
}

// Zooms around the cursor (see zoom_about_canvas_point) rather than the view
// center.
//
// The zoom step is proportional to how far the event says the wheel turned,
// not one fixed step per event. A stepped mouse wheel sends one event per
// notch, so those are unaffected; a trackpad (or any smooth-scrolling wheel)
// sends a stream of small deltas instead, and charging each of them a full
// notch made one two-finger swipe zoom by orders of magnitude.
bool on_wheel(int /*eventType*/, const EmscriptenWheelEvent* e, void* /*userData*/) {
    double notches = 0.0;
    switch (e->deltaMode) {
        case DOM_DELTA_LINE: notches = e->deltaY / kLinesPerNotch; break;
        case DOM_DELTA_PAGE: notches = e->deltaY; break;
        default: notches = e->deltaY / kPixelsPerNotch; break;  // DOM_DELTA_PIXEL
    }
    notches = std::max(-kMaxNotchesPerEvent, std::min(kMaxNotchesPerEvent, notches));

    // deltaY > 0 is a scroll away from the viewer, which zooms out.
    float factor = (float)std::pow(kZoomPerNotch, -notches);
    zoom_about_canvas_point(clamp_zoom_value(g_zoom * factor),
                            (float)e->mouse.targetX, (float)e->mouse.targetY);
    update_scale_bar();
    // The pointer hasn't moved, but the world under it has. The readout itself
    // is refreshed by the redraw below (see draw_frame), which is what covers
    // every other camera move too -- this only keeps the anchor current.
    g_cursor_x = (float)e->mouse.targetX;
    g_cursor_y = (float)e->mouse.targetY;
    g_cursor_inside = true;
    request_redraw();
    return true;
}

void reset_view() {
    g_zoom = g_fit_zoom;
    g_pan_x = g_fit_pan_x;
    g_pan_y = g_fit_pan_y;
    update_scale_bar();
    request_redraw();
}

// Camera read/write, used to reload a layout in place (see the
// "newer version on disk" banner in viewer.js). A reload runs the whole
// parse -> uploadLayers path again, and uploadLayers always re-frames the
// view on the new design's bbox -- fine on first open, but it would throw
// away wherever the user was looking on every re-read, which is exactly the
// thing you don't want while a generator rewrites the file underneath you.
// Capturing before and restoring after keeps the view put.
val getCamera() {
    val out = val::object();
    out.set("zoom", g_zoom);
    out.set("panX", g_pan_x);
    out.set("panY", g_pan_y);
    return out;
}

// Clamped against the *new* design's fit zoom and bbox, not the old one --
// if the layout shrank drastically between reads, the old camera can sit
// outside what the new geometry allows, and the clamps are what keep the
// restore from parking the view in empty space.
void setCamera(float zoom, float pan_x, float pan_y) {
    if (!(zoom > 0.0f)) return;  // also rejects NaN
    g_zoom = clamp_zoom_value(zoom);
    g_pan_x = pan_x;
    g_pan_y = pan_y;
    clamp_pan();
    update_scale_bar();
    request_redraw();
}

bool on_resize(int /*eventType*/, const EmscriptenUiEvent* /*e*/, void* /*userData*/) {
    resize_canvas();
    return true;
}

// Triangulates polys (already fully positioned in whatever coordinate frame
// the caller wants -- world space for static layers, unit space for an
// instance group's shape) into the same JS-facing
// {outlineVertices,outlineRanges,fillVertices} layout parseGdsToLayers has
// always produced, reusable for both. Reports the
// bounding box of every point it consumed via out_min/max (min > max if
// polys was empty) so the caller can fold it into whatever bbox accumulator
// applies (design bbox for static layers, unit-shape bbox for a group -- see
// parseGdsToLayers). Frees every Polygon* in polys before returning.

// Output a layer is built into in pieces of 64 KB, for the same reason the
// input comes in blocks (see layout_reader::PolyBlock): no doubling, and each
// piece fits the space a consumed input block just gave back.
template <typename T>
struct Chunked {
    static constexpr size_t kChunk = 16384;
    std::vector<std::vector<T>> chunks;
    size_t size = 0;
    void push(T v) {
        if (chunks.empty() || chunks.back().size() == kChunk) {
            chunks.emplace_back();
            chunks.back().reserve(kChunk);
        }
        chunks.back().push_back(v);
        size++;
    }
    // Copies the pieces into `array` from `at` on, freeing each as it goes.
    void move_into(val& array, size_t at) {
        for (std::vector<T>& c : chunks) {
            array.call<void>("set", typed_memory_view(c.size(), c.data()), at);
            at += c.size();
            std::vector<T>().swap(c);
        }
        chunks.clear();
        size = 0;
    }
};

// One layer's flattened polygons, triangulated, as the plain typed arrays the
// main thread uploads as they are (see upload_geometry):
//   vertices        x,y floats: every polygon's outline points, back to back,
//                   then the extra points fracture() added for fills it had
//                   to cut up -- outline points first, so the pick pass can
//                   draw just those as snap targets;
//   outlineIndices  each polygon's boundary as GL_LINES pairs into vertices,
//                   closing edge included;
//   fillIndices     triangles into vertices.
// A triangle no longer carries its own copies of its corners, and nothing has
// to be expanded on the main thread before it reaches the GPU. Frees the
// layer's blocks as it consumes them, and reports the box of what it built.
val build_layer_entry(uint64_t tag, WorldLayer& layer, uint64_t& out_polygon_count, double& out_min_x,
                      double& out_max_x, double& out_min_y, double& out_max_y, uint64_t stripe_index = 0,
                      uint64_t stripe_count = 1) {
    out_min_x = HUGE_VAL;
    out_max_x = -HUGE_VAL;
    out_min_y = HUGE_VAL;
    out_max_y = -HUGE_VAL;

    // A striped layer is one too heavy for a single shard, so several shards
    // read it and each takes every stripe_count'th polygon of it (see
    // planShards). The polygons this call skips still belong to it and are
    // still freed below -- it is only their geometry that another shard is
    // producing. Order is what makes the stripes line up: every shard walks
    // the same hierarchy in the same order, and the shape filter drops a shape
    // as soon as it is read, so what survives keeps the order it had.
    auto in_stripe = [stripe_index, stripe_count](uint64_t i) {
        return stripe_count <= 1 || i % stripe_count == stripe_index;
    };

    // Outline points come first in `vertices`; fracture's extra points are
    // numbered from where they end.
    out_polygon_count = 0;
    uint64_t outline_points = 0;
    {
        uint64_t i = 0;
        for (const layout_reader::PolyBlock& b : layer.list.blocks) {
            for (uint32_t k = 0; k < b.count; k++, i++) {
                if (!in_stripe(i)) continue;
                out_polygon_count++;
                outline_points += b.points(k);
            }
        }
    }

    Chunked<float> vertices;
    Chunked<float> extra_vertices;
    Chunked<uint32_t> outline_indices;
    Chunked<uint32_t> fill_indices;
    uint32_t next_vertex = 0;
    uint64_t next_extra = outline_points;
    Array<Vec2> pts = {};
    std::vector<uint32_t> tri_indices;

    uint64_t i = 0;
    for (layout_reader::PolyBlock& b : layer.list.blocks) {
        for (uint32_t k = 0; k < b.count; k++, i++) {
            if (!in_stripe(i)) continue;
            const uint32_t n = b.points(k);
            const uint32_t first = next_vertex;
            pts.count = 0;
            pts.ensure_slots(n);
            for (uint32_t q = b.begin(k); q < b.end(k); q++) {
                const float x = layout_reader::word_float(b.xy[2 * q]);
                const float y = layout_reader::word_float(b.xy[2 * q + 1]);
                vertices.push(x);
                vertices.push(y);
                pts.append_unsafe(Vec2{x, y});
                out_min_x = std::min(out_min_x, (double)x);
                out_max_x = std::max(out_max_x, (double)x);
                out_min_y = std::min(out_min_y, (double)y);
                out_max_y = std::max(out_max_y, (double)y);
            }
            next_vertex += n;
            // A degenerate single-point polygon has no edge to draw.
            if (n >= 2) {
                for (uint32_t q = 0; q < n; q++) {
                    outline_indices.push(first + q);
                    outline_indices.push(first + (q + 1 == n ? 0 : q + 1));
                }
            }

            tri_indices.clear();
            triangulate(pts, tri_indices);
            // A simple polygon with n vertices triangulates into exactly n-2
            // triangles; fewer means triangulate() declined (over the point
            // cap) or bailed partway (degenerate input, e.g. the self-touching
            // comb slits some tools emit to represent holes). Fall back to
            // gdstk's fracture(), whose horizontal/vertical cuts both bound
            // the piece size and split away most degeneracies, and triangulate
            // the pieces. Fill only -- the outline above still traces the
            // original polygon, and the seams the cuts introduce are
            // invisible: normal mode never strokes fill internals, and merge
            // mode's coverage mask unions the pieces back together.
            //
            // Complete means the triangles cover the polygon's area. Not "n-2
            // triangles": the ear clipper drops collinear and repeated points,
            // and a curve with a few of those triangulates completely into
            // fewer, which used to send every such curve through fracture()
            // for nothing.
            bool complete = false;
            if (n >= 3 && !tri_indices.empty()) {
                double polygon_area = 0.0;
                for (uint32_t q = 0, r = n - 1; q < n; r = q++) {
                    polygon_area += pts[r].x * pts[q].y - pts[q].x * pts[r].y;
                }
                polygon_area = std::fabs(polygon_area) * 0.5;
                double covered = 0.0;
                for (size_t t = 0; t + 2 < tri_indices.size(); t += 3) {
                    const Vec2& a = pts[tri_indices[t]];
                    const Vec2& b2 = pts[tri_indices[t + 1]];
                    const Vec2& c = pts[tri_indices[t + 2]];
                    covered += std::fabs((b2.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b2.y - a.y)) * 0.5;
                }
                complete = std::fabs(covered - polygon_area) <= 1e-6 * polygon_area + 1e-12;
            }
            if (complete || n < 3) {
                for (uint32_t idx : tri_indices) fill_indices.push(first + idx);
                continue;
            }
            Polygon whole = {};
            whole.point_array = pts;  // borrowed; handed back below
            Array<Polygon*> pieces = {};
            // precision = 1e-3: coordinates are in microns (see read_layout's
            // unit argument), so cuts snap to a 1 nm grid.
            whole.fracture(kFracturePieceSize, 1e-3, pieces);
            whole.point_array = Array<Vec2>{};
            if (pieces.count == 0) {
                // fracture had nothing to offer -- keep whatever partial
                // triangulation the ear clipper managed.
                for (uint32_t idx : tri_indices) fill_indices.push(first + idx);
            }
            for (uint64_t p = 0; p < pieces.count; p++) {
                Polygon* piece = pieces[p];
                tri_indices.clear();
                triangulate(piece->point_array, tri_indices);
                for (uint32_t idx : tri_indices) fill_indices.push((uint32_t)(next_extra + idx));
                for (uint64_t q = 0; q < piece->point_array.count; q++) {
                    extra_vertices.push((float)piece->point_array[q].x);
                    extra_vertices.push((float)piece->point_array[q].y);
                }
                next_extra += piece->point_array.count;
                piece->clear();
                free_allocation(piece);
            }
            pieces.clear();
        }
        b.release();
    }
    pts.clear();
    layer.list.clear();

    val layer_entry = val::object();
    layer_entry.set("layer", get_layer(tag));
    layer_entry.set("datatype", get_type(tag));
    val vertex_array = val::global("Float32Array").new_(vertices.size + extra_vertices.size);
    const size_t outline_floats = vertices.size;
    vertices.move_into(vertex_array, 0);
    extra_vertices.move_into(vertex_array, outline_floats);
    layer_entry.set("vertices", vertex_array);
    layer_entry.set("outlineVertexCount", (double)outline_points);
    val outline_array = val::global("Uint32Array").new_(outline_indices.size);
    outline_indices.move_into(outline_array, 0);
    layer_entry.set("outlineIndices", outline_array);
    val fill_array = val::global("Uint32Array").new_(fill_indices.size);
    fill_indices.move_into(fill_array, 0);
    layer_entry.set("fillIndices", fill_array);
    layer_entry.set("polygonCount", (double)out_polygon_count);
    const bool have_box = out_polygon_count > 0 && out_min_x <= out_max_x;
    layer_entry.set("minX", have_box ? out_min_x : 0.0);
    layer_entry.set("maxX", have_box ? out_max_x : 0.0);
    layer_entry.set("minY", have_box ? out_min_y : 0.0);
    layer_entry.set("maxY", have_box ? out_max_y : 0.0);
    return layer_entry;
}

// Adds one layer's labels to the entry build_layer_entry produced, and grows
// the design bbox by their origins (a label is part of the design, and a
// text-only layout has no polygons to frame the view on otherwise).
//
// The text crosses to JS as one flat byte blob plus a length per label rather
// than an array of JS strings: same bulk-typed-array convention as the vertex
// data, and the main thread rebuilds the std::strings from the bytes without
// marshalling a JS string per label (see uploadLayers). GDSII/OASIS text is
// bytes with no declared encoding, so nothing here interprets them.
void attach_labels(val& layer_entry, const std::vector<CollectedLabel>& labels, double& min_x, double& max_x,
                   double& min_y, double& max_y) {
    std::vector<uint8_t> chars;
    std::vector<uint32_t> lengths;
    std::vector<float> origins;
    std::vector<uint8_t> anchors;
    lengths.reserve(labels.size());
    origins.reserve(labels.size() * 2);
    anchors.reserve(labels.size());

    for (const CollectedLabel& label : labels) {
        chars.insert(chars.end(), label.text.begin(), label.text.end());
        lengths.push_back((uint32_t)label.text.size());
        origins.push_back((float)label.x);
        origins.push_back((float)label.y);
        anchors.push_back(label.anchor);
        min_x = std::min(min_x, label.x);
        max_x = std::max(max_x, label.x);
        min_y = std::min(min_y, label.y);
        max_y = std::max(max_y, label.y);
    }

    layer_entry.set("textChars", to_uint8_array(chars));
    layer_entry.set("textLengths", to_uint32_array(lengths));
    layer_entry.set("textOrigins", to_float32_array(origins));
    layer_entry.set("textAnchors", to_uint8_array(anchors));
}

// One layer's worth of build_layer_entry work, queued so that all of it --
// static layers, label-only layers, and every instance group's unit shape --
// can be run as a single pass with one honest progress denominator (see
// parseGdsToLayers). The layer stays owned by the map the job was queued
// from; build_layer_entry frees its blocks as it builds.
struct LayerJob {
    uint64_t tag = 0;
    // Which slice of this layer's polygons is this call's to build, when the
    // layer is shared with other shards (see build_layer_entry).
    uint64_t stripe_index = 0;
    uint64_t stripe_count = 1;
    WorldLayer* polys = nullptr;
    val entry = val::undefined();
    uint64_t polygon_count = 0;
    double min_x = HUGE_VAL, max_x = -HUGE_VAL, min_y = HUGE_VAL, max_y = -HUGE_VAL;
};

// Shuffles the *order jobs are run in* (not the order their results are
// emitted in) so the progress bar advances at a roughly even rate. Per-layer
// triangulation cost spans orders of magnitude -- a routing layer with a
// million small polygons against a handful of big filled shapes -- and both
// the queue order and the hash order behind it keep related, similarly
// expensive layers adjacent, so a straight walk sprints through the cheap
// run and then stalls on the expensive one. Interleaving them makes elapsed
// time track the fraction reported. The seed is fixed, so a given layout
// always triangulates in the same order.
void shuffle_run_order(std::vector<size_t>& order) {
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&state]() {  // splitmix64
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    for (size_t i = order.size(); i > 1; i--) {
        std::swap(order[i - 1], order[(size_t)(next() % i)]);
    }
}

// Result of uploading one {outlineVertices,outlineRanges,fillVertices}
// JS entry (as produced by build_layer_entry) to fresh GL
// buffers -- shared by both uploadLayers' static per-layer path and its
// per-(instance group, layer) path, which otherwise did the exact same VBO/
// EBO construction.
struct UploadedGeometry {
    GLuint outline_vbo = 0;
    GLuint outline_ebo = 0;
    GLsizei outline_index_count = 0;
    GLsizei outline_vertex_count = 0;
    GLuint fill_ebo = 0;
    GLsizei fill_index_count = 0;
    uint32_t polygon_count = 0;
    float min_x = HUGE_VAL, max_x = -HUGE_VAL, min_y = HUGE_VAL, max_y = -HUGE_VAL;
};

// Inverse of attach_labels: unpacks a layer entry's flat text arrays into the
// layer's TextLabel list and grows its cull box by the label origins, so a
// layer whose only content is text still passes draw_frame's bbox test.
void upload_labels(LayerBuffer& layer, val entry) {
    val lengths_value = entry["textLengths"];
    if (lengths_value.isUndefined() || lengths_value.isNull()) return;

    std::vector<uint32_t> lengths = convertJSArrayToNumberVector<uint32_t>(lengths_value);
    if (lengths.empty()) return;
    std::vector<uint8_t> chars = convertJSArrayToNumberVector<uint8_t>(entry["textChars"]);
    std::vector<float> origins = convertJSArrayToNumberVector<float>(entry["textOrigins"]);
    std::vector<uint8_t> anchors = convertJSArrayToNumberVector<uint8_t>(entry["textAnchors"]);

    layer.labels.reserve(layer.labels.size() + lengths.size());
    size_t cursor = 0;
    for (size_t i = 0; i < lengths.size(); i++) {
        // Defensive: a truncated payload stops the loop rather than reading
        // past the end of any of the four parallel arrays.
        if (cursor + lengths[i] > chars.size()) break;
        if (i * 2 + 1 >= origins.size() || i >= anchors.size()) break;
        TextLabel label;
        label.x = origins[i * 2];
        label.y = origins[i * 2 + 1];
        label.anchor = anchors[i];
        label.text.assign(reinterpret_cast<const char*>(chars.data()) + cursor, lengths[i]);
        cursor += lengths[i];
        layer.min_x = std::min(layer.min_x, label.x);
        layer.max_x = std::max(layer.max_x, label.x);
        layer.min_y = std::min(layer.min_y, label.y);
        layer.max_y = std::max(layer.max_y, label.y);
        layer.labels.push_back(std::move(label));
    }
}

// A buffer filled straight from a JS typed array: the bytes go from the
// array the Worker transferred to the GPU without a stop on this module's
// heap, which the main thread would otherwise need as large as the biggest
// layer and could never give back. 0 for an empty array.
GLuint upload_js_buffer(GLenum target, val data) {
    const size_t bytes = data["byteLength"].as<size_t>();
    if (bytes == 0) return 0;
    GLuint id = 0;
    glGenBuffers(1, &id);
    glBindBuffer(target, id);
    EM_ASM({ GLctx.bufferData($0, Emval.toValue($1), $2); }, target, data.as_handle(), GL_STATIC_DRAW);
    size_t& slot = g_buffer_bytes[id];
    g_gpu_buffer_bytes -= slot;
    slot = bytes;
    g_gpu_buffer_bytes += slot;
    return id;
}

UploadedGeometry upload_geometry(val entry) {
    UploadedGeometry g;
    val vertices = entry["vertices"];
    val outline_indices = entry["outlineIndices"];
    val fill_indices = entry["fillIndices"];
    // Element buffers are bound into whichever VAO is current, so none is.
    glBindVertexArray(0);
    g.outline_vbo = upload_js_buffer(GL_ARRAY_BUFFER, vertices);
    g.outline_ebo = upload_js_buffer(GL_ELEMENT_ARRAY_BUFFER, outline_indices);
    g.fill_ebo = upload_js_buffer(GL_ELEMENT_ARRAY_BUFFER, fill_indices);
    glBindVertexArray(g_vao);
    g.outline_vertex_count = (GLsizei)entry["outlineVertexCount"].as<double>();
    g.outline_index_count = g.outline_ebo ? (GLsizei)outline_indices["length"].as<double>() : 0;
    g.fill_index_count = g.fill_ebo ? (GLsizei)fill_indices["length"].as<double>() : 0;
    g.polygon_count = (uint32_t)entry["polygonCount"].as<double>();
    if (g.polygon_count > 0) {
        g.min_x = (float)entry["minX"].as<double>();
        g.max_x = (float)entry["maxX"].as<double>();
        g.min_y = (float)entry["minY"].as<double>();
        g.max_y = (float)entry["maxY"].as<double>();
    }
    return g;
}

}  // namespace

// Parses, flattens, and triangulates a layout file (GDSII or OASIS -- the
// format is sniffed from the file's header, see gds_common::detect_format)
// into plain per-layer vertex data -- no GL/DOM touched, so this is safe to
// run inside a Worker (see wasm-worker.js) as well as on the main thread.
// Reports progress via report_progress() as it goes; the caller (JS) is
// expected to relay 'gdsProgress' postMessages to whatever's driving a
// progress bar.
val parseGdsToLayers(const std::string& path, val options) {
    val result = val::object();

    // Sharding options, all absent in the single-worker case: `tags` limits
    // the geometry this call keeps to those layer/datatype pairs (the reader
    // drops the rest as it reads them, see layout_reader.hpp), and
    // labels/hierarchy let the shards that aren't shard 0 skip the parts of the result that describe the whole
    // design rather than a slice of it -- every shard reads the same records
    // and would otherwise produce N identical copies of each.
    Set<Tag> shard_tags = {};
    // tag -> (stripe index, stripe count) for the layers this shard shares
    // with others. A tag absent from here is this shard's alone and is built
    // whole. Empty on an unsplit parse.
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> shard_stripes;
    bool sharded = false;
    bool want_labels = true;
    bool want_hierarchy = true;
    bool release_file = false;
    // Which cell to draw as the top, by name: the viewer's "Top cell" control
    // and the hierarchy's "Open as top". Empty means every top cell, as
    // always. A switch is a fresh parse with this set rather than a redraw of
    // what is already on the GPU, because the flatten has already thrown the
    // hierarchy away by then: the static geometry is one world-space soup per
    // layer with no record of which cell put a polygon there, and the
    // instancing decision (choose_instanced_cells) was made from placement
    // counts under the old roots. A cell opened on its own sits at its own
    // origin, too, which no copy of it in the flattened design does.
    std::string root_name;
    if (!options.isUndefined() && !options.isNull()) {
        val root_opt = options["root"];
        if (root_opt.isString()) root_name = root_opt.as<std::string>();
        val tags = options["tags"];
        if (!tags.isUndefined() && !tags.isNull()) {
            sharded = true;
            std::vector<double> packed = vecFromJSArray<double>(tags);
            for (double value : packed) shard_tags.add((Tag)(uint64_t)value);
        }
        val labels_opt = options["labels"];
        if (!labels_opt.isUndefined()) want_labels = labels_opt.as<bool>();
        val hierarchy_opt = options["hierarchy"];
        if (!hierarchy_opt.isUndefined()) want_hierarchy = hierarchy_opt.as<bool>();
        val release_opt = options["releaseFile"];
        if (!release_opt.isUndefined()) release_file = release_opt.as<bool>();
        // Flat triples -- tag, stripe index, stripe count -- rather than an
        // array of objects, so this crosses as one typed sequence however many
        // layers are shared.
        val stripes = options["stripes"];
        if (!stripes.isUndefined() && !stripes.isNull()) {
            std::vector<double> flat = vecFromJSArray<double>(stripes);
            for (size_t i = 0; i + 2 < flat.size(); i += 3) {
                uint64_t stripe_count = (uint64_t)flat[i + 2];
                if (stripe_count > 1) {
                    shard_stripes[(uint64_t)flat[i]] = {(uint64_t)flat[i + 1], stripe_count};
                }
            }
        }
    }

    report_progress("parsing", 0, 1);
    ErrorCode error_code = ErrorCode::NoError;
    gds_common::FileFormat format = gds_common::FileFormat::Gds;
    // Shapes go to `store` as they are read rather than into the Library (see
    // layout_reader.hpp); g_shapes points at it for the rest of the parse.
    layout_reader::ShapeStore store;
    int format_id = 0;
    Library lib = layout_reader::read_layout(path.c_str(), 1e-6, 1e-2, &format_id, &error_code,
                                             sharded ? &shard_tags : NULL, store);
    format = (gds_common::FileFormat)format_id;
    shard_tags.clear();
    struct ShapesInScope {
        explicit ShapesInScope(layout_reader::ShapeStore* s) { g_shapes = s; }
        ~ShapesInScope() {
            g_shapes = nullptr;
            g_visits_left.clear();
        }
    } shapes_in_scope(&store);
    // The staged bytes are dead the moment the reader is done with them, and
    // on a split parse every shard holds its own copy of the whole file (there
    // is no shared memory between workers), so dropping it here is worth a
    // sizeable fraction of peak footprint on a large layout. Off by default:
    // the single-worker path leaves the caller's staging file where it found
    // it, which is what every existing caller expects.
    if (release_file) std::remove(path.c_str());
    report_progress("parsing", 1, 1);

    if (gds_common::is_fatal(error_code)) {
        result.set("ok", false);
        result.set("error", std::string(gds_common::error_string(error_code, format)));
        lib.free_all();
        return result;
    }

    // The cells we actually render at top level (each an instance-count root;
    // see gds_common::default_roots). base_counts seeds compute_instance_count
    // with 1 per root.
    std::vector<Cell*> roots = gds_common::default_roots(lib);

    // The file's own top cells, by name, whichever one is drawn: the list the
    // viewer's Top cell control offers. Reported by every shard (it is a few
    // names), so no shard has to be the one that knows.
    val top_names = val::array();
    for (Cell* root : roots) top_names.call<void>("push", std::string(root->name ? root->name : ""));

    // A requested root that names no cell in this file (a reload after the
    // cell was renamed or deleted) falls back to the default rather than
    // failing the load; `root` in the result says which one was drawn.
    Cell* chosen = root_name.empty() ? nullptr : lib.get_cell(root_name.c_str());
    if (chosen) roots.assign(1, chosen);

    std::unordered_map<Cell*, double> base_counts;
    for (Cell* root : roots) base_counts[root] += 1.0;

    // The cell tree for the viewer's hierarchy panel. Built here, before the
    // flatten allocates the design's worth of polygons, because it needs the
    // Library's own reference arrays and only holds a box per cell.
    // Ports gdsfactory/kfactory wrote into the file, if any: listed per cell in
    // the hierarchy and expanded to world space for the overlay. Positions in
    // the metadata are in database units; the geometry is in the library unit.
    val hierarchy = val::array();
    val ports_js = val::array();
    if (want_hierarchy) {
        kfactory_ports::CellPorts cell_ports =
            kfactory_ports::read(lib, lib.unit > 0.0 ? lib.precision / lib.unit : 1.0);
        hierarchy = build_hierarchy(lib, roots, cell_ports);
        ports_js = collect_world_ports(roots, cell_ports);
    }

    // Decide which cells are reused enough to GPU-instance, then split the
    // design into static geometry + one instance group per instanced cell.
    std::unordered_map<Cell*, bool> instanced = choose_instanced_cells(lib, base_counts);
    compute_visit_counts(lib, roots, instanced);

    WorldLayers by_layer_static;
    std::unordered_map<Cell*, InstanceGroupPolys> groups;
    LabelSink labels;
    labels.enabled = want_labels;
    uint64_t root_index = 0;
    for (Cell* root : roots) {
        collect_instanced(root, Affine2D{}, instanced, by_layer_static, groups, labels);
        root_index++;
        report_progress("flattening", root_index, roots.size());
    }

    // Build the unit shape (once) for every cell that actually got instances.
    for (auto& kv : groups) {
        build_cell_template(kv.first, kv.second.by_layer_unit);
    }

    // Labels inside instanced cells. Unlike the geometry, these aren't drawn
    // through GPU instancing (glyphs are built per label at a fixed pixel
    // size, so there's no shared unit shape to instance), so each placement
    // gets its own world-space copy -- which is what kMaxLabels bounds.
    for (auto& kv : groups) {
        Array<Label*> cell_labels = {};
        kv.first->get_labels(true, -1, false, 0, cell_labels);
        for (uint64_t i = 0; i < cell_labels.count; i++) {
            Label* label = cell_labels[i];
            for (const Affine2D& placement : kv.second.instances) {
                Vec2 p = placement.apply_point(label->origin);
                labels.add(label->tag, p.x, p.y, (uint8_t)label->anchor, label->text);
            }
            label->clear();
            free_allocation(label);
        }
        cell_labels.clear();
    }
    if (labels.capped) {
        EM_ASM({ console.log('[GDS] label limit reached (' + $0 + ') -- some labels will not be drawn'); },
               (double)kMaxLabels);
    }
    if (store.clamped) {
        EM_ASM({ console.warn('[GDS] coordinates beyond 32-bit database units were clamped'); });
    }

    // Everything below works from the flattened layers alone, so the
    // Library and whatever the store still holds go now, before the
    // triangulation's output is built. The groups' cell names are the one
    // thing still wanted from them.
    std::unordered_map<Cell*, std::string> group_names;
    for (auto& kv : groups) group_names[kv.first] = kv.first->name ? kv.first->name : "";
    store.cells.clear();
    g_visits_left.clear();
    lib.free_all();

    double min_x = HUGE_VAL, max_x = -HUGE_VAL;
    double min_y = HUGE_VAL, max_y = -HUGE_VAL;
    uint64_t total_polygons = 0;

    val layers = val::array();

    // Queue every layer that needs triangulating -- static ones first, then
    // label-only ones, then each instance group's unit shape -- and build
    // them all in one shuffled pass below. Queue order is the order results
    // are emitted in (and so the order layers stack in), which is why the
    // shuffle permutes a separate index list rather than the jobs themselves.
    std::vector<LayerJob> jobs;
    WorldLayer no_polygons;  // label-only layers: text, no geometry
    auto queue_job = [&jobs, &shard_stripes](uint64_t tag, WorldLayer& polys) {
        LayerJob job;
        job.tag = tag;
        job.polys = &polys;
        auto stripe = shard_stripes.find(tag);
        if (stripe != shard_stripes.end()) {
            job.stripe_index = stripe->second.first;
            job.stripe_count = stripe->second.second;
        }
        jobs.push_back(job);
    };

    for (auto& entry : by_layer_static) queue_job(entry.first, entry.second);
    size_t static_end = jobs.size();

    // Tags that only ever appear as labels still become layers of their own
    // (real decks do put pin text on a texttype with no geometry on it).
    for (auto& kv : labels.by_tag) {
        if (by_layer_static.count(kv.first) == 0) queue_job(kv.first, no_polygons);
    }
    size_t label_only_end = jobs.size();

    // Each group's jobs occupy jobs[cursor, end) -- the end index recorded
    // here, the cursor walked forward as the group loop below consumes them.
    // The cell comes along for its name, which is the only stable handle a
    // split parse's shards share for the same group (see the `cell` field the
    // group entry carries).
    struct GroupJobs {
        std::string name;
        InstanceGroupPolys* polys;
        size_t end;
    };
    std::vector<GroupJobs> group_job_ends;
    for (auto& kv : groups) {
        for (auto& entry : kv.second.by_layer_unit) queue_job(entry.first, entry.second);
        group_job_ends.push_back({group_names[kv.first], &kv.second, jobs.size()});
    }

    std::vector<size_t> run_order(jobs.size());
    for (size_t i = 0; i < run_order.size(); i++) run_order[i] = i;
    shuffle_run_order(run_order);

    uint64_t layer_index = 0;
    for (size_t i : run_order) {
        LayerJob& job = jobs[i];
        job.entry = build_layer_entry(job.tag, *job.polys, job.polygon_count, job.min_x, job.max_x, job.min_y,
                                      job.max_y, job.stripe_index, job.stripe_count);
        layer_index++;
        report_progress("triangulating", layer_index, jobs.size());
    }

    const std::vector<CollectedLabel> kNoLabels;
    for (size_t i = 0; i < static_end; i++) {
        LayerJob& job = jobs[i];
        if (job.polygon_count > 0 && job.min_x <= job.max_x) {
            min_x = std::min(min_x, job.min_x);
            max_x = std::max(max_x, job.max_x);
            min_y = std::min(min_y, job.min_y);
            max_y = std::max(max_y, job.max_y);
        }
        auto label_it = labels.by_tag.find(job.tag);
        attach_labels(job.entry, label_it != labels.by_tag.end() ? label_it->second : kNoLabels, min_x, max_x,
                      min_y, max_y);
        total_polygons += job.polygon_count;
        layers.call<void>("push", job.entry);
    }

    for (size_t i = static_end; i < label_only_end; i++) {
        LayerJob& job = jobs[i];
        attach_labels(job.entry, labels.by_tag.find(job.tag)->second, min_x, max_x, min_y, max_y);
        layers.call<void>("push", job.entry);
    }

    // Each instance group becomes one JS entry: a flat per-instance affine
    // array (6 floats each -- col0.xy, col1.xy, translate.xy) plus the group's
    // unit shape split by layer the same way static layers are. The group's
    // world footprint is the unit-shape bbox's four corners mapped through
    // every instance affine (rotation/mirror can vary per instance, so a
    // simple min/max of translations isn't enough) -- used both to grow the
    // design bbox here and, on the main thread, each touched layer's cull box.
    val instance_groups_js = val::array();
    size_t group_job_cursor = label_only_end;
    for (auto& gr : group_job_ends) {
        InstanceGroupPolys& group = *gr.polys;
        double group_min_x = HUGE_VAL, group_max_x = -HUGE_VAL;
        double group_min_y = HUGE_VAL, group_max_y = -HUGE_VAL;
        val group_layers = val::array();
        uint64_t unit_polygon_count_sum = 0;

        for (size_t i = group_job_cursor; i < gr.end; i++) {
            LayerJob& job = jobs[i];
            if (job.polygon_count > 0 && job.min_x <= job.max_x) {
                group_min_x = std::min(group_min_x, job.min_x);
                group_max_x = std::max(group_max_x, job.max_x);
                group_min_y = std::min(group_min_y, job.min_y);
                group_max_y = std::max(group_max_y, job.max_y);
            }
            unit_polygon_count_sum += job.polygon_count;
            group_layers.call<void>("push", job.entry);
        }
        group_job_cursor = gr.end;

        // A group with nothing to draw: the cell is placed often enough to be
        // instanced, but none of the layers this call read has geometry in it.
        // On an unsplit parse that means a cell with no geometry at all; on a
        // shard it means the cell's geometry belongs to a different shard, and
        // every shard would otherwise emit the same group with the same
        // per-instance transforms and no layers to use them -- one full copy
        // of the instance data per shard, uploaded to draw nothing.
        if (group_layers["length"].as<unsigned>() == 0) continue;

        uint64_t instance_count = group.instances.size();
        total_polygons += unit_polygon_count_sum * instance_count;

        std::vector<float> instances_flat;
        instances_flat.reserve(group.instances.size() * kInstanceStrideFloats);
        double g_min_x = HUGE_VAL, g_max_x = -HUGE_VAL, g_min_y = HUGE_VAL, g_max_y = -HUGE_VAL;
        bool have_unit_bbox = unit_polygon_count_sum > 0 && group_min_x <= group_max_x;
        Vec2 unit_corners[4] = {{group_min_x, group_min_y},
                                {group_max_x, group_min_y},
                                {group_min_x, group_max_y},
                                {group_max_x, group_max_y}};
        for (const Affine2D& m : group.instances) {
            instances_flat.push_back((float)m.a);
            instances_flat.push_back((float)m.c);
            instances_flat.push_back((float)m.b);
            instances_flat.push_back((float)m.d);
            instances_flat.push_back((float)m.tx);
            instances_flat.push_back((float)m.ty);
            if (have_unit_bbox) {
                for (const Vec2& corner : unit_corners) {
                    Vec2 w = m.apply_point(corner);
                    g_min_x = std::min(g_min_x, w.x);
                    g_max_x = std::max(g_max_x, w.x);
                    g_min_y = std::min(g_min_y, w.y);
                    g_max_y = std::max(g_max_y, w.y);
                }
            }
        }

        if (have_unit_bbox && instance_count > 0) {
            min_x = std::min(min_x, g_min_x);
            max_x = std::max(max_x, g_max_x);
            min_y = std::min(min_y, g_min_y);
            max_y = std::max(max_y, g_max_y);
        }

        val group_bbox = val::object();
        group_bbox.set("minX", g_min_x);
        group_bbox.set("maxX", g_max_x);
        group_bbox.set("minY", g_min_y);
        group_bbox.set("maxY", g_max_y);

        val group_entry = val::object();
        group_entry.set("instances", to_float32_array(instances_flat));
        group_entry.set("layers", group_layers);
        group_entry.set("bbox", group_bbox);
        // Which cell this group stands for. Only a split parse uses it: the
        // shards each see the same instanced cells but only the layers they
        // own, so one cell yields one group per shard that holds any of its
        // geometry -- each carrying a full copy of the per-instance
        // transforms. Left alone that is N copies of the instance buffer on
        // the GPU and N instanced draw calls a frame where there should be
        // one, so the main thread folds them back together by this name (see
        // mergeShardResults in viewer.js).
        group_entry.set("cell", gr.name);
        instance_groups_js.call<void>("push", group_entry);
    }

    // min > max is the "nothing at all in this layout" sentinel: neither a
    // polygon nor a label ever widened it (label origins count -- a layout
    // that is only text still has to be framed on something).
    bool have_bbox = min_x <= max_x;
    val bbox = val::object();
    bbox.set("minX", have_bbox ? min_x : 0.0);
    bbox.set("maxX", have_bbox ? max_x : 0.0);
    bbox.set("minY", have_bbox ? min_y : 0.0);
    bbox.set("maxY", have_bbox ? max_y : 0.0);

    result.set("ok", true);
    result.set("error", std::string(gds_common::error_string(error_code, format)));
    result.set("format", std::string(gds_common::format_name(format)));
    result.set("layers", layers);
    result.set("instanceGroups", instance_groups_js);
    result.set("hierarchy", hierarchy);
    result.set("topCells", top_names);
    result.set("root", chosen ? val(root_name) : val::null());
    result.set("ports", ports_js);
    result.set("bbox", bbox);
    // Whether the box above is a real one. Reported alongside rather than
    // folded into it, so the box keeps the plain four-number shape every
    // caller (and every cell's box in the hierarchy) already has. A shard of a
    // split parse whose layers turned out to hold nothing reports the zero box
    // like any empty layout, and merging that into the other shards' boxes
    // would drag the design's framing out to include a point no geometry
    // occupies -- see unionBbox in viewer.js.
    result.set("hasGeometry", have_bbox);
    result.set("totalPolygons", total_polygons);
    result.set("totalLabels", labels.count);
    result.set("labelsCapped", labels.capped);
    return result;
}

// ---- Click to inspect (see inspect.hpp) ----
// The inspect index lives in a Worker of its own, built from the same bytes
// the slot was parsed from: inspectLoad reads the file and keeps it as a
// hierarchy, inspectAt asks it what is under a point. One per module, which is
// one per Worker; the main thread never builds one.
//
// Reading the file takes far more memory than the index it leaves behind
// (gdstk's library is the whole file as objects), and a wasm heap never
// shrinks, so a Worker that read the file would hold that peak for as long as
// it answered clicks. So with `snapshot` set, inspectLoad hands the built
// index back as flat arrays instead of keeping it, and the viewer passes them
// to a fresh Worker's inspectRestore: the one that stays up holds the index
// and nothing else.
std::unique_ptr<inspect::Index> g_inspect;

template <typename T>
val typed_array(const char* type, const std::vector<T>& data) {
    val array = val::global(type).new_(data.size());
    array.call<void>("set", typed_memory_view(data.size(), data.data()));
    return array;
}

val snapshot_to_val(inspect::Snapshot&& snap) {
    val out = val::object();
    out.set("grid", snap.grid);
    out.set("root", snap.root);
    val names = val::array();
    for (const std::string& name : snap.names) names.call<void>("push", name);
    out.set("names", names);
    out.set("roots", typed_array("Uint32Array", snap.roots));
    out.set("counts", typed_array("Float64Array", snap.counts));
    // Each array is copied out and its wasm-side copy dropped before the
    // next, so the two never both hold the whole index.
    out.set("xy", typed_array("Int32Array", snap.xy));
    std::vector<int32_t>().swap(snap.xy);
    out.set("starts", typed_array("Uint32Array", snap.starts));
    std::vector<uint32_t>().swap(snap.starts);
    out.set("tagIndex", typed_array("Uint32Array", snap.tag_index));
    std::vector<uint32_t>().swap(snap.tag_index);
    out.set("tags", typed_array("Float64Array", snap.tags));
    // Placements cross as their own bytes: the struct is plain data.
    {
        val bytes = val::global("Uint8Array").new_(snap.placements.size() * sizeof(inspect::Placement));
        bytes.call<void>("set", typed_memory_view(snap.placements.size() * sizeof(inspect::Placement),
                                                  reinterpret_cast<const uint8_t*>(snap.placements.data())));
        out.set("placements", bytes);
    }
    std::vector<inspect::Placement>().swap(snap.placements);
    {
        val bytes = val::global("Uint8Array").new_(snap.labels.size() * sizeof(inspect::LabelRecord));
        bytes.call<void>("set", typed_memory_view(snap.labels.size() * sizeof(inspect::LabelRecord),
                                                  reinterpret_cast<const uint8_t*>(snap.labels.data())));
        out.set("labels", bytes);
    }
    std::vector<inspect::LabelRecord>().swap(snap.labels);
    {
        val bytes = val::global("Uint8Array").new_(snap.text.size());
        bytes.call<void>("set",
                         typed_memory_view(snap.text.size(), reinterpret_cast<const uint8_t*>(snap.text.data())));
        out.set("text", bytes);
    }
    std::string().swap(snap.text);
    out.set("reps", typed_array("Float64Array", snap.reps));
    out.set("boxes", typed_array("Float64Array", snap.boxes));
    out.set("nodeProperties", typed_array("Uint32Array", snap.node_properties));
    out.set("polygonProperties", typed_array("Uint32Array", snap.polygon_properties));
    out.set("labelProperties", typed_array("Uint32Array", snap.label_properties));
    out.set("placementProperties", typed_array("Uint32Array", snap.placement_properties));
    // The table the ids point into. The answering Worker never reads it (a
    // hit carries ids), so the viewer keeps it and resolves them itself.
    out.set("propertyLists", snap.property_lists);
    return out;
}

val inspectLoad(const std::string& path, val options) {
    val result = val::object();
    std::string root_name;
    bool release_file = false;
    if (!options.isUndefined() && !options.isNull()) {
        val root_opt = options["root"];
        if (root_opt.isString()) root_name = root_opt.as<std::string>();
        val release_opt = options["releaseFile"];
        if (!release_opt.isUndefined()) release_file = release_opt.as<bool>();
    }
    g_inspect.reset();

    ErrorCode error_code = ErrorCode::NoError;
    gds_common::FileFormat format = gds_common::FileFormat::Gds;
    // Read the way the parse reads (see layout_reader.hpp): the index takes
    // each cell's polygons from the store, where they are already in the
    // database units it keeps.
    layout_reader::ShapeStore store;
    int format_id = 0;
    Library lib = layout_reader::read_layout(path.c_str(), 1e-6, 1e-2, &format_id, &error_code, NULL, store);
    format = (gds_common::FileFormat)format_id;
    if (release_file) std::remove(path.c_str());
    if (gds_common::is_fatal(error_code)) {
        lib.free_all();
        result.set("ok", false);
        result.set("error", std::string(gds_common::error_string(error_code, format)));
        return result;
    }
    g_inspect = std::make_unique<inspect::Index>();
    g_inspect->build(lib, root_name, &store);
    store.cells.clear();
    lib.free_all();

    result.set("ok", true);
    result.set("root", g_inspect->root().empty() ? val::null() : val(g_inspect->root()));
    result.set("grid", g_inspect->grid());
    result.set("vertices", (double)g_inspect->vertex_count());
    result.set("polygons", (double)g_inspect->polygon_count());
    result.set("placements", (double)g_inspect->placement_count());
    result.set("labels", (double)g_inspect->label_count());
    val snapshot_opt = options.isUndefined() || options.isNull() ? val::undefined() : options["snapshot"];
    if (!snapshot_opt.isUndefined() && snapshot_opt.as<bool>()) {
        result.set("snapshot", snapshot_to_val(g_inspect->take()));
        g_inspect.reset();
    }
    return result;
}

// The other half of inspectLoad's `snapshot`: an index rebuilt from the
// arrays a reading Worker handed back.
void inspectRestore(val snap) {
    inspect::Snapshot in;
    in.grid = snap["grid"].as<double>();
    in.root = snap["root"].as<std::string>();
    val names = snap["names"];
    const unsigned count = names["length"].as<unsigned>();
    in.names.reserve(count);
    for (unsigned i = 0; i < count; i++) in.names.push_back(names[i].as<std::string>());
    in.roots = convertJSArrayToNumberVector<uint32_t>(snap["roots"]);
    in.counts = convertJSArrayToNumberVector<double>(snap["counts"]);
    in.xy = convertJSArrayToNumberVector<int32_t>(snap["xy"]);
    in.starts = convertJSArrayToNumberVector<uint32_t>(snap["starts"]);
    in.tag_index = convertJSArrayToNumberVector<uint32_t>(snap["tagIndex"]);
    in.tags = convertJSArrayToNumberVector<double>(snap["tags"]);
    // Copied straight into the vector's storage, as the bytes they left as.
    val placement_bytes = snap["placements"];
    in.placements.resize(placement_bytes["length"].as<size_t>() / sizeof(inspect::Placement));
    val(typed_memory_view(in.placements.size() * sizeof(inspect::Placement),
                          reinterpret_cast<uint8_t*>(in.placements.data())))
        .call<void>("set", placement_bytes);
    val label_bytes = snap["labels"];
    in.labels.resize(label_bytes["length"].as<size_t>() / sizeof(inspect::LabelRecord));
    val(typed_memory_view(in.labels.size() * sizeof(inspect::LabelRecord),
                          reinterpret_cast<uint8_t*>(in.labels.data())))
        .call<void>("set", label_bytes);
    val text_bytes = snap["text"];
    in.text.resize(text_bytes["length"].as<size_t>());
    val(typed_memory_view(in.text.size(), reinterpret_cast<uint8_t*>(in.text.data()))).call<void>("set", text_bytes);
    in.reps = convertJSArrayToNumberVector<double>(snap["reps"]);
    in.boxes = convertJSArrayToNumberVector<double>(snap["boxes"]);
    in.node_properties = convertJSArrayToNumberVector<uint32_t>(snap["nodeProperties"]);
    in.polygon_properties = convertJSArrayToNumberVector<uint32_t>(snap["polygonProperties"]);
    in.label_properties = convertJSArrayToNumberVector<uint32_t>(snap["labelProperties"]);
    in.placement_properties = convertJSArrayToNumberVector<uint32_t>(snap["placementProperties"]);
    g_inspect = std::make_unique<inspect::Index>();
    g_inspect->restore(std::move(in));
}

// `ranks` is flat (tag, rank) pairs: the layers drawn right now and where each
// sits in the draw order, so hidden layers are never hit and the answer comes
// back topmost first (see getLayerStack, which the main thread builds it from).
// `label_px` is world µm per screen pixel while labels are drawn, and 0 while
// they are not, which leaves them out.
val inspectAt(double x, double y, double tolerance, val ranks, unsigned limit, double label_px) {
    val result = val::object();
    val hits_js = val::array();
    result.set("hits", hits_js);
    result.set("total", 0);
    result.set("truncated", false);
    if (!g_inspect) return result;

    std::unordered_map<Tag, double> rank_of;
    std::vector<double> flat = convertJSArrayToNumberVector<double>(ranks);
    for (size_t i = 0; i + 1 < flat.size(); i += 2) rank_of[(Tag)(uint64_t)flat[i]] = flat[i + 1];

    inspect::QueryResult found = g_inspect->query(x, y, tolerance, rank_of, limit, label_px);
    for (const inspect::Hit& hit : found.hits) {
        val h = val::object();
        h.set("kind", std::string(hit.label ? "label" : "polygon"));
        h.set("layer", get_layer(hit.tag));
        h.set("datatype", get_type(hit.tag));
        h.set("area", hit.area);
        h.set("edgeDistance", hit.edge_distance);
        val points = val::global("Float64Array").new_(hit.points.size());
        points.call<void>("set", typed_memory_view(hit.points.size(), hit.points.data()));
        h.set("points", points);
        val path = val::array();
        for (const inspect::PathStep& step : hit.path) {
            val s = val::object();
            s.set("cell", step.cell);
            s.set("sibling", (double)step.sibling);
            s.set("siblings", (double)step.siblings);
            s.set("copy", (double)step.copy);
            s.set("copies", (double)step.copies);
            s.set("column", (double)step.column);
            s.set("row", (double)step.row);
            // Ids into the snapshot's propertyLists, 0 for none.
            s.set("cellProperties", step.cell_properties);
            s.set("referenceProperties", step.reference_properties);
            // [minX, minY, maxX, maxY] in world µm: what this step's
            // placement covers (see PathStep::box).
            val box = val::array();
            for (double v : step.box) box.call<void>("push", v);
            s.set("box", box);
            path.call<void>("push", s);
        }
        h.set("path", path);
        h.set("properties", hit.properties);
        val placement = val::object();
        placement.set("a", hit.placement.a);
        placement.set("b", hit.placement.b);
        placement.set("c", hit.placement.c);
        placement.set("d", hit.placement.d);
        placement.set("tx", hit.placement.tx);
        placement.set("ty", hit.placement.ty);
        h.set("placement", placement);
        if (hit.label) {
            // Crosses as findLabels' text does, so the card and a label
            // search show the same string.
            h.set("text", hit.text);
            val box = val::array();
            for (int k = 0; k < 4; k++) box.call<void>("push", (double)hit.box[k]);
            h.set("box", box);
            h.set("rotation", hit.rotation);
            h.set("magnification", hit.magnification);
        }
        hits_js.call<void>("push", h);
    }
    result.set("total", (double)found.total);
    result.set("truncated", found.truncated);
    return result;
}

void inspectRelease() { g_inspect.reset(); }

// The GL-upload half of a load: takes the plain per-layer
// vertex data produced by parseGdsToLayers() (either called directly, or
// reconstructed from a Worker's 'gdsResult' postMessage) and turns it into
// VBOs + camera framing. Must run on the main thread (owns the GL context).
void uploadLayers(val layers_data, val instance_groups_data, val bbox_data, int slot) {
    if (!g_gl_ready) return;
    if (slot < 0 || slot >= kSlotCount) slot = 0;

    // Whether anything was on screen before this call that is *not* what this
    // call is replacing. It decides whether the camera is allowed to jump:
    // framing the design is right when a load is what first put something on
    // screen, and wrong when the user is already looking at the other layout
    // through a camera they positioned themselves.
    bool other_loaded = false;
    for (int i = 0; i < kSlotCount; i++) {
        if (i != slot && (g_slot_polygons[i] > 0 || g_slot_labels[i] > 0)) other_loaded = true;
    }

    clear_layers_for_slot(slot);
    // Rulers are anchored to the old file's geometry -- drop them rather than
    // leaving stale ones floating over the new design.
    g_measurements.clear();
    clear_edge_state();
    g_measure_pending = false;
    g_snap_active = false;
    // The ports belong to the old file too; the new file's arrive through
    // setPorts once this upload is done (viewer.js calls it right after).
    g_ports.clear();
    g_port_name_chars.clear();
    g_port_name_offsets.clear();
    g_ports_capped = false;
    g_port_top_count = 0;

    unsigned layer_count = layers_data["length"].as<unsigned>();
    unsigned group_count = instance_groups_data["length"].as<unsigned>();

    // Reserve enough capacity that g_layers never reallocates while this
    // function holds a raw pointer into it (see the group loop below) -- a
    // layer that only appears inside a repeated reference, never directly at
    // the top level, creates a brand new entry while processing groups.
    uint64_t max_new_layers = layer_count;
    for (unsigned gi = 0; gi < group_count; gi++) {
        max_new_layers += instance_groups_data[gi]["layers"]["length"].as<unsigned>();
    }
    g_layers.reserve(g_layers.size() + max_new_layers);

    std::unordered_map<uint64_t, size_t> layer_index_by_tag;
    uint64_t total_polygons = 0;
    uint64_t total_labels = 0;

    for (unsigned i = 0; i < layer_count; i++) {
        val entry = layers_data[i];
        LayerBuffer layer_buffer;
        layer_buffer.source = slot;
        layer_buffer.layer = entry["layer"].as<uint32_t>();
        layer_buffer.datatype = entry["datatype"].as<uint32_t>();

        UploadedGeometry g = upload_geometry(entry);
        layer_buffer.outline_vbo = g.outline_vbo;
        layer_buffer.outline_ebo = g.outline_ebo;
        layer_buffer.outline_index_count = g.outline_index_count;
        layer_buffer.outline_vertex_count = g.outline_vertex_count;
        layer_buffer.fill_ebo = g.fill_ebo;
        layer_buffer.fill_index_count = g.fill_index_count;
        layer_buffer.fill_vao = g.fill_ebo ? make_vao(g.outline_vbo, g.fill_ebo, 0) : 0;
        layer_buffer.outline_vao = make_vao(g.outline_vbo, g.outline_ebo, 0);
        layer_buffer.polygon_count = g.polygon_count;
        layer_buffer.min_x = g.min_x;
        layer_buffer.max_x = g.max_x;
        layer_buffer.min_y = g.min_y;
        layer_buffer.max_y = g.max_y;
        total_polygons += g.polygon_count;
        // After the geometry bbox, since it widens the same fields.
        upload_labels(layer_buffer, entry);
        total_labels += layer_buffer.labels.size();

        apply_layer_colors(layer_buffer);
        layer_index_by_tag[layer_buffer.tag()] = g_layers.size();
        g_layers.push_back(std::move(layer_buffer));
    }

    // Instanced cells: one shared per-instance affine buffer per group (see
    // InstancedBatch), plus one InstancedBatch per layer the group's unit
    // shape touches -- possibly on a layer with no static geometry of its own
    // at all, hence find-or-create rather than an index lookup. The whole
    // group's precomputed world bbox (which already accounts for per-instance
    // rotation/mirror -- see parseGdsToLayers) is folded into each touched
    // layer's cull box.
    for (unsigned gi = 0; gi < group_count; gi++) {
        val group = instance_groups_data[gi];
        std::vector<float> instances = convertJSArrayToNumberVector<float>(group["instances"]);
        GLsizei instance_count = (GLsizei)(instances.size() / kInstanceStrideFloats);
        if (instance_count == 0) continue;

        val group_bbox = group["bbox"];
        float gb_min_x = (float)group_bbox["minX"].as<double>();
        float gb_max_x = (float)group_bbox["maxX"].as<double>();
        float gb_min_y = (float)group_bbox["minY"].as<double>();
        float gb_max_y = (float)group_bbox["maxY"].as<double>();
        bool have_group_bbox = gb_min_x <= gb_max_x;

        GLuint instance_vbo = 0;
        glGenBuffers(1, &instance_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, instance_vbo);
        buffer_data_tracked(GL_ARRAY_BUFFER, instance_vbo, (GLsizeiptr)(instances.size() * sizeof(float)),
                            instances.data(), GL_STATIC_DRAW);

        val group_layers = group["layers"];
        unsigned group_layer_count = group_layers["length"].as<unsigned>();
        // The batches this group adds, to be given its unit box once every
        // layer's part of it has been measured, and each layer's vertex
        // count, to pick the boxes' color by.
        std::vector<std::pair<size_t, size_t>> group_batches;
        std::vector<std::pair<GLsizei, uint64_t>> group_tags;
        float unit_box[4] = {HUGE_VALF, HUGE_VALF, -HUGE_VALF, -HUGE_VALF};
        for (unsigned li = 0; li < group_layer_count; li++) {
            val entry = group_layers[li];
            uint32_t layer_number = entry["layer"].as<uint32_t>();
            uint32_t datatype = entry["datatype"].as<uint32_t>();
            uint64_t tag = make_tag(layer_number, datatype);
            UploadedGeometry g = upload_geometry(entry);

            LayerBuffer* layer_buffer;
            auto it = layer_index_by_tag.find(tag);
            if (it != layer_index_by_tag.end()) {
                layer_buffer = &g_layers[it->second];
            } else {
                LayerBuffer new_layer;
                new_layer.source = slot;
                new_layer.layer = layer_number;
                new_layer.datatype = datatype;
                apply_layer_colors(new_layer);
                layer_index_by_tag[tag] = g_layers.size();
                g_layers.push_back(std::move(new_layer));
                layer_buffer = &g_layers.back();
            }

            InstancedBatch batch;
            batch.fill_ebo = g.fill_ebo;
            batch.fill_index_count = g.fill_index_count;
            batch.outline_vbo = g.outline_vbo;
            batch.outline_ebo = g.outline_ebo;
            batch.outline_index_count = g.outline_index_count;
            batch.outline_vertex_count = g.outline_vertex_count;
            batch.instance_vbo = instance_vbo;
            batch.instance_count = instance_count;
            batch.fill_vao = g.fill_ebo ? make_vao(g.outline_vbo, g.fill_ebo, instance_vbo) : 0;
            batch.outline_vao = make_vao(g.outline_vbo, g.outline_ebo, instance_vbo);
            layer_buffer->instanced_batches.push_back(batch);
            group_batches.emplace_back((size_t)(layer_buffer - g_layers.data()),
                                       layer_buffer->instanced_batches.size() - 1);
            if (g.polygon_count > 0 && g.min_x <= g.max_x) {
                unit_box[0] = std::min(unit_box[0], g.min_x);
                unit_box[1] = std::min(unit_box[1], g.min_y);
                unit_box[2] = std::max(unit_box[2], g.max_x);
                unit_box[3] = std::max(unit_box[3], g.max_y);
                group_tags.emplace_back(g.outline_vertex_count, tag);
            }

            uint64_t logical_count = (uint64_t)g.polygon_count * (uint64_t)instance_count;
            layer_buffer->polygon_count += (uint32_t)logical_count;
            total_polygons += logical_count;

            if (g.polygon_count > 0 && have_group_bbox) {
                layer_buffer->min_x = std::min(layer_buffer->min_x, gb_min_x);
                layer_buffer->max_x = std::max(layer_buffer->max_x, gb_max_x);
                layer_buffer->min_y = std::min(layer_buffer->min_y, gb_min_y);
                layer_buffer->max_y = std::max(layer_buffer->max_y, gb_max_y);
            }
        }
        if (group_tags.empty() || !have_group_bbox) continue;
        const float unit_w = unit_box[2] - unit_box[0], unit_h = unit_box[3] - unit_box[1];
        float extent_min = HUGE_VALF, extent_max = 0.0f;
        for (GLsizei i = 0; i < instance_count; i++) {
            const float* m = &instances[(size_t)i * kInstanceStrideFloats];
            const float ex = std::fabs(m[0]) * unit_w + std::fabs(m[2]) * unit_h;
            const float ey = std::fabs(m[1]) * unit_w + std::fabs(m[3]) * unit_h;
            const float e = std::max(ex, ey);
            extent_min = std::min(extent_min, e);
            extent_max = std::max(extent_max, e);
        }
        for (const auto& [layer_index, batch_index] : group_batches) {
            InstancedBatch& batch = g_layers[layer_index].instanced_batches[batch_index];
            std::copy(unit_box, unit_box + 4, batch.unit_box);
            batch.extent_min = extent_min;
            batch.extent_max = extent_max;
        }
        if (!g_unit_quad_vbo) {
            const float quad[12] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
            glGenBuffers(1, &g_unit_quad_vbo);
            glBindBuffer(GL_ARRAY_BUFFER, g_unit_quad_vbo);
            buffer_data_tracked(GL_ARRAY_BUFFER, g_unit_quad_vbo, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);
        }
        std::stable_sort(group_tags.begin(), group_tags.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        SmallInstanceGroup small;
        small.vao = make_vao(g_unit_quad_vbo, 0, instance_vbo);
        small.instance_count = instance_count;
        small.slot = slot;
        small.extent_min = extent_min;
        std::copy(unit_box, unit_box + 4, small.unit_box);
        small.world_box[0] = gb_min_x;
        small.world_box[1] = gb_min_y;
        small.world_box[2] = gb_max_x;
        small.world_box[3] = gb_max_y;
        for (const auto& entry : group_tags) small.tags.push_back(entry.second);
        g_small_groups.push_back(std::move(small));
    }

    double min_x = bbox_data["minX"].as<double>();
    double max_x = bbox_data["maxX"].as<double>();
    double min_y = bbox_data["minY"].as<double>();
    double max_y = bbox_data["maxY"].as<double>();

    // Labels count as content: a layout with nothing but text still has to be
    // framed on its bbox rather than falling back to the origin-at-zoom-1 case.
    bool slot_has_content = (total_polygons > 0 || total_labels > 0) && min_x <= max_x;
    g_slot_bbox[slot][0] = slot_has_content ? (float)min_x : HUGE_VALF;
    g_slot_bbox[slot][1] = slot_has_content ? (float)max_x : -HUGE_VALF;
    g_slot_bbox[slot][2] = slot_has_content ? (float)min_y : HUGE_VALF;
    g_slot_bbox[slot][3] = slot_has_content ? (float)max_y : -HUGE_VALF;
    g_slot_polygons[slot] = total_polygons;
    g_slot_labels[slot] = total_labels;

    // Framing and pan clamping are over the union of the loaded slots, not
    // over the one that just arrived.
    refit_to_union();

    if (other_loaded) {
        // A second layout arriving next to one the user is already reading:
        // leave the camera exactly where they put it, only re-clamping in case
        // the union just moved out from under it.
        clamp_pan();
    } else {
        g_zoom = g_fit_zoom;
        g_pan_x = g_fit_pan_x;
        g_pan_y = g_fit_pan_y;
    }

    g_total_polygons = g_slot_polygons[0] + g_slot_polygons[1];
    g_total_labels = g_slot_labels[0] + g_slot_labels[1];
    g_text_dirty = true;

    // #renderStats is a placeholder draw_frame overwrites every redraw (see
    // update_render_stats) with the live visible-polygon-count / rendering-
    // mode readout -- kept as a separate span so draw_frame's per-frame
    // update doesn't have to re-set the static title/count text above it.
    set_inner_html_trusted("ui", "<b>GDSII Core Engine Active</b><br>Polygons: " + std::to_string(g_total_polygons) +
                              "<br>Labels: " + std::to_string(g_total_labels) +
                              "<br><span id=\"renderStats\"></span>");
    update_scale_bar();
    request_redraw();
}

void showLoadError(const std::string& message) {
    // Write the visible panel FIRST and unconditionally: #ui below sits inside
    // the debug panel, which is closed unless the debug command opened it, and
    // a failure early enough to leave GL uninitialized is exactly when the user
    // most needs to see why.
    //
    // Neither sink here takes `message` as markup: it can carry a filename, a
    // gdstk string, or a message the host built from a ?src= parameter. This
    // one uses set_inner_text; #ui below goes through set_labelled_text for
    // the same reason. #ui used to concatenate it into innerHTML, which made
    // a crafted ?src= link an injection vector -- being inside a display:none
    // panel does not help, since innerHTML parses and inserts either way.
    set_inner_text("loadError", std::string("Could not open this layout\n\n") + message);

    if (!g_gl_ready) return;
    clear_layers();
    // With no layers draw_frame early-returns and can't take the ruler labels
    // down, so do it here directly.
    g_measurements.clear();
    clear_edge_state();
    g_measure_pending = false;
    g_snap_active = false;
    update_measure_labels();
    set_labelled_text("ui", "Error", message);
    request_redraw();
}

// Synchronous single-call path kept for callers that don't need progress
// Parse one leaf .lyp block -- the region covering a single layer, containing
// exactly one <source> -- and insert it into g_lyp_info under `category`. A
// no-op when the block has no numeric <source> (e.g. a subgroup header, or
// the format's catch-all "*/*") or is bound to a layout other than the first.
// An entry without colors is still kept (its name and visibility apply; the
// colors fall back to the hash defaults in apply_layer_colors). group_visible
// carries the enclosing group node's <visible> flag: the format hides every
// child of an invisible group regardless of the child's own flag.
void parse_lyp_leaf(const std::string& block, const std::string& category, bool group_visible) {
    // <source> is "layer/datatype@layout-index" (e.g. "250/9@1"). Split off the
    // layer at '/', then the datatype up to '@' (or end). A missing datatype
    // defaults to 0.
    std::string source_text;
    if (!lyp_util::extract_tag_value(block, "source", source_text)) return;

    // A numeric layout index (@2, @3, ...) binds the entry to the Nth loaded
    // layout -- this viewer only ever has one, so entries for other layouts
    // are skipped rather than misapplied. "@1", "@*", and no index all apply.
    size_t at_pos = source_text.find('@');
    if (at_pos != std::string::npos) {
        std::string idx_text = lyp_util::trim(source_text.substr(at_pos + 1));
        char* idx_endptr = nullptr;
        long layout_index = strtol(idx_text.c_str(), &idx_endptr, 10);
        if (idx_endptr != idx_text.c_str() && layout_index != 1) return;
    }

    size_t slash_pos = source_text.find('/');
    std::string layer_text = lyp_util::trim(source_text.substr(0, slash_pos));
    if (layer_text.empty()) return;
    char* endptr = nullptr;
    long layer_number = strtol(layer_text.c_str(), &endptr, 10);
    if (endptr == layer_text.c_str()) return;

    long datatype_number = 0;
    if (slash_pos != std::string::npos) {
        std::string dt_text = source_text.substr(slash_pos + 1);
        if (at_pos != std::string::npos) dt_text = dt_text.substr(0, dt_text.find('@'));
        dt_text = lyp_util::trim(dt_text);
        char* dt_endptr = nullptr;
        long parsed = strtol(dt_text.c_str(), &dt_endptr, 10);
        // Only take a fully numeric datatype; a wildcard ("*") leaves it 0.
        if (dt_endptr != dt_text.c_str()) datatype_number = parsed;
    }

    LypEntry entry;
    entry.order = g_lyp_order_counter++;
    entry.group = category;

    std::string fill_text, frame_text;
    entry.has_fill = lyp_util::extract_tag_value(block, "fill-color", fill_text);
    entry.has_frame = lyp_util::extract_tag_value(block, "frame-color", frame_text);
    if (entry.has_fill) {
        entry.fill_color = lyp_util::hex_to_rgba(fill_text, 0.55f);
        if (entry.fill_color[3] == 0.0f) entry.has_fill = false;
    }
    if (entry.has_frame) {
        entry.frame_color = lyp_util::hex_to_rgba(frame_text, 0.9f);
        if (entry.frame_color[3] == 0.0f) entry.has_frame = false;
    }

    std::string brightness_text;
    if (entry.has_fill && lyp_util::extract_tag_value(block, "fill-brightness", brightness_text)) {
        lyp_util::apply_brightness(entry.fill_color,
                                   strtol(lyp_util::trim(brightness_text).c_str(), nullptr, 10));
    }
    if (entry.has_frame && lyp_util::extract_tag_value(block, "frame-brightness", brightness_text)) {
        lyp_util::apply_brightness(entry.frame_color,
                                   strtol(lyp_util::trim(brightness_text).c_str(), nullptr, 10));
    }

    std::string name_text;
    if (lyp_util::extract_tag_value(block, "name", name_text)) entry.name = lyp_util::trim(name_text);

    std::string pattern_text;
    if (lyp_util::extract_tag_value(block, "dither-pattern", pattern_text)) {
        entry.pattern = lyp_util::trim(pattern_text);
    }

    std::string visible_text;
    if (lyp_util::extract_tag_value(block, "visible", visible_text)) {
        std::string v = lyp_util::trim(visible_text);
        entry.visible = !(v == "false" || v == "0");
    }
    entry.visible = entry.visible && group_visible;

    g_lyp_info[make_tag((uint32_t)layer_number, (uint32_t)datatype_number)] = entry;
}

// Reads every <custom-dither-pattern> in a .lyp into g_lyp_custom_list and
// returns the text with those blocks removed, so the <name> each one carries
// cannot be mistaken for a layer's by the scan that follows. A pattern's
// number -- the n a layer's "Cn" refers to -- is its <order> minus one.
std::string take_custom_patterns(const std::string& xml_text) {
    g_lyp_custom_list.clear();
    std::string rest;
    size_t pos = 0;
    while (true) {
        size_t content = 0;
        size_t open = lyp_util::find_open_tag(xml_text, "custom-dither-pattern", pos, content);
        if (open == std::string::npos) break;
        size_t close = xml_text.find("</custom-dither-pattern>", content);
        if (close == std::string::npos) break;
        rest += xml_text.substr(pos, open - pos);
        pos = close + std::strlen("</custom-dither-pattern>");

        std::string block = xml_text.substr(content, close - content);
        std::string order_text;
        if (!lyp_util::extract_tag_value(block, "order", order_text)) continue;
        char* end = nullptr;
        std::string trimmed = lyp_util::trim(order_text);
        long order = strtol(trimmed.c_str(), &end, 10);
        if (end == trimmed.c_str() || order < 1) continue;
        std::vector<std::string> rows;
        for (const std::string& line : lyp_util::extract_all_tag_values(block, "line")) {
            rows.push_back(lyp_util::trim(line));
        }
        fill_patterns::Pattern pattern;
        if (fill_patterns::parse_pattern_rows(rows, pattern)) {
            g_lyp_custom_list.emplace_back((int)order - 1, pattern);
        }
    }
    rest += xml_text.substr(pos);
    return rest;
}

void loadLypText(const std::string& xml_text_in) {
    g_lyp_info.clear();
    g_lyp_order_counter = 0;

    std::string xml_text = take_custom_patterns(lyp_util::strip_xml_comments(xml_text_in));
    upload_fill_patterns();

    // Multi-tab files: <layer-properties-tabs> wraps one <layer-properties>
    // element per tab. Parse only the first tab -- mirroring the usual initial
    // view -- instead of letting later tabs' entries overwrite earlier ones.
    // (find_open_tag can't match "<layer-properties-tabs" for the "<layer-
    // properties" prefix search below since '-' follows the name, so the first
    // hit is the first real tab.)
    if (xml_text.find("<layer-properties-tabs") != std::string::npos) {
        size_t tab_content = 0;
        if (lyp_util::find_open_tag(xml_text, "layer-properties", 0, tab_content) != std::string::npos) {
            size_t tab_close = xml_text.find("</layer-properties>", tab_content);
            if (tab_close != std::string::npos) {
                xml_text = xml_text.substr(tab_content, tab_close - tab_content);
            }
        }
    }

    // .lyp: the root <layer-properties> holds top-level <properties>
    // blocks. A <properties> block is either a single layer (has <source>
    // directly) or a group -- a <name> (the category, e.g. "Metals") plus one
    // or more <group-members>, each itself a layer or a further nested subgroup.
    // <properties> never nests; only <group-members> does. So: walk top-level
    // <properties> blocks; when a block contains <group-members>, its leading
    // <name> is the category; then flatten every <group-members> region into
    // leaf entries. Splitting on "<group-members>" flattens nested subgroups
    // too (a subgroup-header region carries no <source>, so parse_lyp_leaf skips
    // it), and every leaf inherits the outermost category -- exactly the flat
    // two-level (category -> layers) view the sidebar wants.
    size_t block_start = 0;
    size_t prop_pos = lyp_util::find_open_tag(xml_text, "properties", 0, block_start);
    while (prop_pos != std::string::npos) {
        size_t next_start = 0;
        size_t next_prop = lyp_util::find_open_tag(xml_text, "properties", block_start, next_start);
        size_t block_end = (next_prop == std::string::npos) ? xml_text.length() : next_prop;
        std::string top_block = xml_text.substr(block_start, block_end - block_start);
        prop_pos = next_prop;
        block_start = next_start;

        size_t leaf_start = 0;
        size_t first_members = lyp_util::find_open_tag(top_block, "group-members", 0, leaf_start);
        if (first_members == std::string::npos) {
            // Flat single-layer entry, no category.
            parse_lyp_leaf(top_block, "", true);
            continue;
        }

        // The group node's own <name>/<visible> live before the first
        // <group-members>. Its visibility cascades to every leaf below.
        std::string header = top_block.substr(0, first_members);
        std::string category;
        std::string name_text;
        if (lyp_util::extract_tag_value(header, "name", name_text)) category = lyp_util::trim(name_text);
        bool group_visible = true;
        std::string visible_text;
        if (lyp_util::extract_tag_value(header, "visible", visible_text)) {
            std::string v = lyp_util::trim(visible_text);
            group_visible = !(v == "false" || v == "0");
        }

        for (size_t m = first_members; m != std::string::npos;) {
            size_t next_leaf_start = 0;
            size_t next_m = lyp_util::find_open_tag(top_block, "group-members", leaf_start, next_leaf_start);
            size_t leaf_end = (next_m == std::string::npos) ? top_block.length() : next_m;
            parse_lyp_leaf(top_block.substr(leaf_start, leaf_end - leaf_start), category, group_visible);
            m = next_m;
            leaf_start = next_leaf_start;
        }
    }

    apply_lyp_to_layers();
    request_redraw();
}

// Small UI-facing summary (layer number, display name, CSS colors,
// visibility) for building the sidebar layer list in JS -- no per-polygon
// geometry crosses this boundary, just one short string/bool/number tuple
// per layer. Ordered with .lyp-defined layers first (in the order they
// appeared in the file, matching how such files are usually presented), then any
// .lyp-less layers present in the GDS, sorted numerically.
val getLayers() {
    std::vector<const LayerBuffer*> ordered;
    ordered.reserve(g_layers.size());
    for (const LayerBuffer& l : g_layers) ordered.push_back(&l);

    std::sort(ordered.begin(), ordered.end(), [](const LayerBuffer* a, const LayerBuffer* b) {
        auto ita = g_lyp_info.find(a->tag());
        auto itb = g_lyp_info.find(b->tag());
        bool has_a = ita != g_lyp_info.end();
        bool has_b = itb != g_lyp_info.end();
        if (has_a != has_b) return has_a;
        if (has_a && has_b && ita->second.order != itb->second.order)
            return ita->second.order < itb->second.order;
        if (a->layer != b->layer) return a->layer < b->layer;
        if (a->datatype != b->datatype) return a->datatype < b->datatype;
        // Same (layer, datatype) from two slots: A before B, so the viewer can
        // fold the run into one row without having to sort it again.
        return a->source < b->source;
    });

    val result = val::array();
    int idx = 0;
    for (const LayerBuffer* l : ordered) {
        val obj = val::object();
        obj.set("layer", l->layer);
        obj.set("datatype", l->datatype);
        // Which loaded layout this entry came from. With one layout loaded
        // every entry says 0 and callers can ignore it; with two, it is what
        // tells "this layer is in both files" from "this layer was added or
        // removed", which is the first thing a comparison wants to know.
        obj.set("source", l->source);
        auto it = g_lyp_info.find(l->tag());
        obj.set("name", it != g_lyp_info.end() ? it->second.name : std::string());
        obj.set("group", it != g_lyp_info.end() ? it->second.group : std::string());
        obj.set("fillColor", rgba_to_css(l->fill_color));
        obj.set("frameColor", rgba_to_css(l->frame_color));
        // The fill pattern, by its .lyp name ("I5", "C0").
        obj.set("pattern", l->pattern_name);
        obj.set("visible", l->visible);
        // What's actually on this layer in this file. A PDK's .lyp names a
        // hundred-odd layers and any one design uses a handful of them, so
        // "how much is here" is the difference between a list you scan and a
        // list you search. Both counts are logical, not GPU-side: polygons
        // include instanced copies (see LayerBuffer::polygon_count), and the
        // label count is what makes a text-only layer -- no polygons at all,
        // which real decks do have -- read as populated rather than empty.
        obj.set("polygonCount", l->polygon_count);
        obj.set("labelCount", (uint32_t)l->labels.size());
        result.set(idx++, obj);
    }
    return result;
}

// Toggle a single (layer, datatype). g_lyp_info is updated too so the
// visibility sticks across a GDS reload (apply_layer_colors reads it back).
void setLayerVisible(uint32_t layer_number, uint32_t datatype, bool visible) {
    invalidate_frame_cache();
    uint64_t tag = make_tag(layer_number, datatype);
    // Every slot's copy of the layer, not the first one found: the viewer
    // shows one row per (layer, datatype) across both loaded layouts, so
    // hiding that row has to hide the layer in both. There is no way to ask
    // for one slot's copy alone, deliberately -- a layer visible in one
    // layout and hidden in the other would make the two look different for a
    // reason that has nothing to do with the designs.
    for (LayerBuffer& l : g_layers) {
        if (l.tag() == tag) l.visible = visible;
    }
    auto it = g_lyp_info.find(tag);
    if (it != g_lyp_info.end()) it->second.visible = visible;
    g_text_dirty = true;  // the label buffer only holds visible layers' labels
    request_redraw();
}

// ---- Label search -----------------------------------------------------------
// A layout's own TEXT labels are its index: pad names, port names, block names,
// pin numbers. Which one you want is a string, so the viewer has to be able to
// look one up by it -- and the strings only exist here (LayerBuffer::labels,
// filled once by upload_labels and never handed back to JS, since a full chip's
// worth of them is far too much to hold a second time on the other side).
//
// ASCII case-insensitive substring match, in scan order rather than ranked:
// with a query broad enough to have a best match somewhere past the cap, the
// honest answer is the count plus "narrow it", not a ranking of the arbitrary
// prefix that fits. `limit` bounds the returned array only -- `total` counts
// every match -- so the panel can say "200 of 1,340" instead of implying 200
// was all there was.
//
// Hidden layers are searched too: a label you're hunting for is often on a
// layer you turned off, and "no such label" would be the wrong answer to give
// because of that. Each hit carries its layer's visibility so the row can say
// which ones aren't on screen.
char lower_ascii(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

// `needle` must already be lowercased; `haystack` is folded as it's compared,
// so nothing is allocated per label -- this runs over every label in the design
// on every keystroke.
bool contains_ci(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    const size_t last = haystack.size() - needle.size();
    for (size_t i = 0; i <= last; i++) {
        size_t j = 0;
        while (j < needle.size() && lower_ascii(haystack[i + j]) == needle[j]) j++;
        if (j == needle.size()) return true;
    }
    return false;
}

val findLabels(const std::string& query_in, unsigned limit) {
    val out = val::object();
    val hits = val::array();
    uint64_t total = 0;
    int emitted = 0;

    std::string needle = query_in;
    for (char& c : needle) c = lower_ascii(c);

    // An empty query is "nothing asked for", not "everything matches" -- the
    // panel clears its result list on it rather than listing the design.
    if (!needle.empty()) {
        for (const LayerBuffer& l : g_layers) {
            for (const TextLabel& label : l.labels) {
                if (!contains_ci(label.text, needle)) continue;
                total++;
                if ((unsigned)emitted >= limit) continue;
                val obj = val::object();
                obj.set("text", label.text);
                obj.set("x", (double)label.x);
                obj.set("y", (double)label.y);
                obj.set("layer", l.layer);
                obj.set("datatype", l.datatype);
                // Which loaded layout this label is in. With two of them the
                // same search runs over both, and a hit that does not say
                // which design it came from is worse than no hit.
                obj.set("source", l.source);
                auto it = g_lyp_info.find(l.tag());
                obj.set("name", it != g_lyp_info.end() ? it->second.name : std::string());
                obj.set("visible", l.visible);
                hits.set(emitted++, obj);
            }
        }
    }

    out.set("total", (double)total);
    out.set("hits", hits);
    return out;
}


void setShowInfill(bool show) {
    g_show_infill = show;
    request_redraw();
}

// Fill: Solid in the Display panel -- with the fill on, every layer is filled
// flat in its translucent fill color instead of with its pattern.
void setSolidFill(bool solid) {
    g_solid_fill = solid;
    request_redraw();
}

// The panel's "Text" checkbox: draw GDSII/OASIS labels over the geometry (see
// draw_text). Pure render state -- the labels themselves are held from the
// moment the layout loads, so toggling never re-parses anything.
void setShowText(bool show) {
    if (g_show_text == show) return;
    g_show_text = show;
    g_text_dirty = true;
    request_redraw();
}

// The dat.gui "Merge Overlaps" checkbox -- see g_merge_mode/draw_layer_merged.
void setMergeMode(bool on) {
    g_merge_mode = on;
    request_redraw();
}

// ---- Comparison slots -------------------------------------------------------

// How opaquely a slot draws. The panel's blend slider drives the pair as
// alpha[0] = 1-t, alpha[1] = t, so either end is a clean single-layout view.
void setSlotAlpha(int slot, float alpha) {
    if (slot < 0 || slot >= kSlotCount) return;
    g_slot_alpha[slot] = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
    request_redraw();
}

// Nudge each loaded layout toward its own hue, for telling them apart at a
// blend where they otherwise look like one layout. Off by default: it trades
// away the .lyp palette, which is how layers are told apart.
void setSlotTint(bool on) {
    g_slot_tint = on;
    request_redraw();
}

// Unloads one slot's geometry, leaving the other's alone. The viewer calls
// this when a comparison drops back to a single layout.
void clearSlot(int slot) {
    if (!g_gl_ready || slot < 0 || slot >= kSlotCount) return;
    clear_layers_for_slot(slot);
    // Whatever is left is the whole design again. The camera stays where the
    // user left it -- unloading the layout they were comparing against is no
    // reason to move the view off what they were looking at -- but it does get
    // re-clamped, since the box it is held inside just shrank.
    refit_to_union();
    clamp_pan();
    update_measure_labels();
    update_scale_bar();
    request_redraw();
}

// The difference highlight (see draw_diff_highlight). Meaningless with one
// layout loaded, where every layer agrees with an empty other side and
// nothing is drawn, so it needs no guard of its own.
void setDiffHighlight(bool on) {
    g_diff_highlight = on;
    request_redraw();
}

// The panel's "Grid" checkbox: the background reference grid (see draw_grid).
void setShowGrid(bool show) {
    g_show_grid = show;
    request_redraw();
}

// VS Code's active theme, pushed in by viewer.js's theme block on startup and
// on every theme change (see g_light_theme). Layers are recolored rather than
// re-uploaded: only the fallback palette changes, and it's a function of the
// layer/datatype pair, so no geometry is touched. Callers that render the
// panel need to re-read getLayers() afterwards for the row color chips.
void setTheme(bool light) {
    g_light_theme = light;
    g_bg_color = light ? std::array<float, 3>{0.98f, 0.98f, 0.985f}
                       : std::array<float, 3>{0.06f, 0.06f, 0.07f};
    g_ink_color = light ? std::array<float, 3>{0.08f, 0.08f, 0.10f}
                        : std::array<float, 3>{1.0f, 1.0f, 1.0f};
    g_highlight_color = light ? std::array<float, 3>{0.12f, 0.44f, 0.82f}
                              : std::array<float, 3>{0.29f, 0.62f, 1.0f};
    for (LayerBuffer& layer : g_layers) resolve_layer_colors(layer);
    request_redraw();
}

// Drops every ruler, finished or half-placed. The panel's "Clear rulers" row,
// and every path where a new file replaces the geometry the rulers referred to.
void clearMeasurements() {
    g_measurements.clear();
    clear_edge_state();
    g_measure_pending = false;
    g_snap_active = false;
    // No DOM in headless (plain Node) runs -- same guard as everywhere else
    // that touches GL state.
    if (!g_gl_ready) return;
    // draw_frame early-returns with no layers, so it can't take the labels down
    // itself in the load-error path -- do it directly.
    update_measure_labels();
    request_redraw();
}

// What Escape means for the ruler, in one call so the two halves can't drift
// apart: abandon the measurement being placed, or -- if there wasn't one --
// clear the finished ones. Two steps rather than one because a ruler you are
// halfway through placing is a mistake to back out of, while the ones already
// down are work you may well want to keep -- one key shouldn't do both. Returns
// which of the two it did, so the caller can leave measure mode only on the
// press that had nothing left to cancel.
//
// A first edge waiting for its second counts as a measurement being placed,
// and the finished edge pairs are cleared along with the rulers.
bool escapeMeasure() {
    const bool cancelled_pending = g_measure_pending || g_edge_pending;
    if (cancelled_pending) {
        g_measure_pending = false;
        g_edge_pending = false;
    } else {
        g_measurements.clear();
        clear_edge_state();
    }
    g_snap_active = false;
    if (g_gl_ready) {
        update_measure_labels();
        request_redraw();
    }
    return cancelled_pending;
}

int measurementCount() {
    return (int)g_measurements.size();
}

// Every finished ruler as a flat {x0,y0,x1,y1} tuple, for a host mirroring
// measurements onto another viewer -- there is no way to enumerate them from
// JS otherwise, only this count. Marshaled the same way getCamera/getLayers
// already do (plain scalar fields through val::object()/val::array()) rather
// than a typed-array view: there is no existing typed_memory_view usage
// anywhere in this file's JS-facing surface, and a handful of rulers is
// nowhere near where that would matter the way per-polygon geometry does.
val getMeasurements() {
    val result = val::array();
    int idx = 0;
    for (const Measurement& m : g_measurements) {
        val obj = val::object();
        obj.set("x0", m.x0);
        obj.set("y0", m.y0);
        obj.set("x1", m.x1);
        obj.set("y1", m.y1);
        result.set(idx++, obj);
    }
    return result;
}

// Appends a finished measurement without touching measure mode or whatever
// ruler the user here is mid-way through placing (g_measure_pending) -- a
// ruler mirrored from another viewer is already complete, not something this
// viewer's own user has to click through, and must not cancel their
// in-progress one.
void addMeasurement(float x0, float y0, float x1, float y1) {
    g_measurements.push_back({x0, y0, x1, y1});
    request_redraw();
}

// The crosshair cursor while either measuring tool is on, so the canvas
// itself says a click there measures.
void update_tool_cursor() {
    if (!g_gl_ready) return;  // no DOM in headless (plain Node) runs
    val canvas = dom_root().call<val>("getElementById", std::string("glCanvas"));
    if (!canvas.isNull() && !canvas.isUndefined()) {
        canvas["style"].set("cursor", std::string(g_measure_mode || g_edge_mode ? "crosshair" : "default"));
    }
}

// Ruler on/off -- i.e. measure mode vs pan mode (the Pan | Measure row / M
// key in viewer.js). While on, canvas clicks measure instead of pan (see
// on_mousedown); wheel zoom still works. The crosshair cursor is the mode's
// visual cue on the canvas itself.
//
// Leaving the mode drops the half-placed ruler but keeps the finished ones: a
// completed measurement is an annotation on the layout, not part of a mode you
// happen to be in, and having to stay in measure mode to keep looking at one
// was the whole reason only a single ruler ever existed.
void setMeasureMode(bool on) {
    g_measure_mode = on;
    g_dragging = false;
    if (!on) {
        g_measure_pending = false;
        g_snap_active = false;
        release_pick_cache();
        if (g_gl_ready) {
            update_measure_labels();
            request_redraw();
        }
    }
    update_tool_cursor();
}

// ---- Edge measurements (Edges mode) ----------------------------------------
// Edges mode leaves the mouse handling as Pan mode has it -- a drag pans, and
// viewer.js tells a click from a drag -- so all this side keeps is the state
// to draw. viewer.js finds the edge under the pointer and reports it here.

// The edge a click would pick, drawn faintly so it can be aimed at; or none.
void setEdgeHover(bool show, double x0, double y0, double x1, double y1) {
    const bool was = g_edge_hover_active;
    g_edge_hover_active = show;
    if (show) g_edge_hover = {x0, y0, x1, y1};
    if (show || was) request_redraw();
}

// A clicked edge: the first of a pair, or the second, which finishes it.
// Returns whether it finished one. The same edge twice is ignored rather than
// measured against itself.
bool pickEdge(double x0, double y0, double x1, double y1) {
    const EdgeSegment s{x0, y0, x1, y1};
    bool finished = false;
    if (!g_edge_pending) {
        g_edge_first = s;
        g_edge_pending = true;
    } else {
        const EdgeSegment& f = g_edge_first;
        const bool same = (f.x0 == x0 && f.y0 == y0 && f.x1 == x1 && f.y1 == y1) ||
                          (f.x0 == x1 && f.y0 == y1 && f.x1 == x0 && f.y1 == y0);
        if (same) return false;
        g_edge_measurements.push_back({g_edge_first, s});
        g_edge_pending = false;
        finished = true;
    }
    if (g_gl_ready) {
        update_measure_labels();
        request_redraw();
    }
    return finished;
}

void setEdgeMode(bool on) {
    g_edge_mode = on;
    if (!on) {
        g_edge_pending = false;
        g_edge_hover_active = false;
        if (g_gl_ready) {
            update_measure_labels();
            request_redraw();
        }
    }
    update_tool_cursor();
}

int edgeMeasurementCount() {
    return (int)g_edge_measurements.size();
}

// Every finished edge pair, with what its label says: the two edges, the
// angle between them (the arc's, and folded to [0, 90]), whether they are
// parallel, and the closest points and distance between them.
val getEdgeMeasurements() {
    val result = val::array();
    int idx = 0;
    for (const EdgeMeasurement& m : g_edge_measurements) {
        const EdgeGeometry g = edge_geometry(m.a, m.b);
        auto seg = [](const EdgeSegment& s) {
            val o = val::object();
            o.set("x0", s.x0);
            o.set("y0", s.y0);
            o.set("x1", s.x1);
            o.set("y1", s.y1);
            return o;
        };
        val obj = val::object();
        obj.set("a", seg(m.a));
        obj.set("b", seg(m.b));
        obj.set("angle", g.parallel ? 0.0 : g.arc_deg);
        obj.set("acuteAngle", g.acute_deg);
        obj.set("parallel", g.parallel);
        obj.set("distance", g.distance);
        val closest = val::object();
        closest.set("x0", g.pax);
        closest.set("y0", g.pay);
        closest.set("x1", g.pbx);
        closest.set("y1", g.pby);
        obj.set("closest", closest);
        result.set(idx++, obj);
    }
    return result;
}

// Appends a finished edge pair, leaving a half-picked one alone (see
// addMeasurement).
void addEdgeMeasurement(double ax0, double ay0, double ax1, double ay1, double bx0, double by0, double bx1,
                        double by1) {
    g_edge_measurements.push_back({{ax0, ay0, ax1, ay1}, {bx0, by0, bx1, by1}});
    request_redraw();
}

// Replaces all marker state with the flattened payload built by
// flattenMarkerModel() (marker-parsers.js): plain typed arrays, one bulk
// convertJSArrayToNumberVector copy each -- no chatty per-item objects across
// the boundary (same convention as uploadLayers). CPU-side state is populated
// unconditionally so headless Node runs work; GL work is deferred to the
// lazy rebuild in draw_markers() (request_redraw() is a no-op headlessly).
void setMarkers(val data) {
    g_markers.poly_verts = convertJSArrayToNumberVector<float>(data["polyVerts"]);
    g_markers.poly_counts = convertJSArrayToNumberVector<uint32_t>(data["polyVertCounts"]);
    g_markers.poly_item_ids = convertJSArrayToNumberVector<uint32_t>(data["polyItemIds"]);
    g_markers.edge_verts = convertJSArrayToNumberVector<float>(data["edgeVerts"]);
    g_markers.edge_item_ids = convertJSArrayToNumberVector<uint32_t>(data["edgeItemIds"]);
    g_markers.item_category = convertJSArrayToNumberVector<int32_t>(data["itemCategory"]);
    g_markers.item_bboxes = convertJSArrayToNumberVector<float>(data["itemBBoxes"]);
    g_marker_categories.assign((size_t)data["categories"]["length"].as<unsigned>(), MarkerCategoryGL{});
    g_selected_marker = -1;
    g_markers_dirty = true;
    request_redraw();
}

void clearMarkers() {
    g_markers = MarkerGeom{};
    g_marker_categories.clear();
    g_selected_marker = -1;
    g_markers_dirty = false;
    // Safe headlessly: every buffer name is still 0 there, so no GL call runs.
    delete_marker_gl_buffers();
    request_redraw();
}

void setMarkerCategoryVisible(int category_index, bool visible) {
    if (category_index < 0 || (size_t)category_index >= g_marker_categories.size()) return;
    if (g_marker_categories[(size_t)category_index].visible == visible) return;
    g_marker_categories[(size_t)category_index].visible = visible;
    g_markers_dirty = true;
    request_redraw();
}

void setSelectedMarker(int item_id) {
    if (g_selected_marker == item_id) return;
    g_selected_marker = item_id;
    g_markers_dirty = true;
    request_redraw();
}

// Overall marker-overlay opacity, 0..1 (the panel's Opacity slider). A pure
// draw-time alpha scale -- no VBO rebuild.
void setMarkerOpacity(double opacity) {
    float value = (float)std::clamp(opacity, 0.0, 1.0);
    if (value == g_marker_opacity) return;
    g_marker_opacity = value;
    request_redraw();
}

// Frames the camera on a world-space box with 4x padding -- used by the
// marker browser's item rows (and reusable for a future "zoom to all
// markers"). Degenerate axes (points, axis-aligned edges) only need an
// epsilon to keep the division finite: a zero-width axis then contributes an
// astronomical zoom candidate that either loses the min() to the real axis
// (an edge) or -- for a pure point -- gets capped by clamp_zoom_value's
// kMaxZoomPxPerUm ceiling, which is exactly the "as close as the camera goes"
// framing a point marker wants. Anything larger here (an earlier version
// floored the box at 20px-at-fit-zoom worth of world space) swamps typical
// sub-µm DRC markers and leaves the view zoomed way out.
void zoomToBox(double min_x, double min_y, double max_x, double max_y) {
    if (!g_gl_ready) return;
    if (!std::isfinite(min_x) || !std::isfinite(min_y) || !std::isfinite(max_x) || !std::isfinite(max_y)) return;
    if (min_x > max_x || min_y > max_y) return;
    double w = std::max(max_x - min_x, 1e-9);
    double h = std::max(max_y - min_y, 1e-9);
    double zoom = std::min((double)g_canvas_width / w, (double)g_canvas_height / h) / 4.0;
    g_zoom = clamp_zoom_value((float)zoom);
    g_pan_x = (float)((min_x + max_x) * 0.5);
    g_pan_y = (float)((min_y + max_y) * 0.5);
    clamp_pan();
    update_scale_bar();
    request_redraw();
}

// Centers the view on a world coordinate without changing the zoom -- the
// panel's "Go to (x, y)" box, whose whole purpose is pasting a coordinate out
// of a DRC report or a Slack message. Zoom is deliberately left alone: the
// caller knows the coordinate, not how much around it they want to see, and
// re-framing would throw away a zoom level they had already chosen.
//
// Returns whether the point actually ended up on screen. clamp_pan keeps the
// camera within reach of the design's bbox, so a coordinate from a different
// file (or a typo with an extra digit) silently parks the view at the nearest
// edge of the layout; saying so is the difference between "that point isn't in
// this design" and an unexplained jump to a corner.
bool goToPoint(double x, double y) {
    if (!g_gl_ready) return false;
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    g_pan_x = (float)x;
    g_pan_y = (float)y;
    clamp_pan();
    update_scale_bar();
    request_redraw();
    float half_w = (float)g_canvas_width * 0.5f / g_zoom;
    float half_h = (float)g_canvas_height * 0.5f / g_zoom;
    return std::fabs((double)g_pan_x - x) <= (double)half_w &&
           std::fabs((double)g_pan_y - y) <= (double)half_h;
}

// Drops the fading crosshair on a world coordinate (see draw_goto_flash). Its
// own call rather than part of goToPoint, because the two callers of the pan
// want different marks: "Go to Coordinate" has nothing but the coordinate to
// point at, while a label search already leaves its own box around the label it
// found, and two annotations on one spot say no more than one does.
void flashPoint(double x, double y) {
    if (!g_gl_ready) return;
    if (!std::isfinite(x) || !std::isfinite(y)) return;
    g_goto_x = (float)x;
    g_goto_y = (float)y;
    // performance.now(), the same clock the rAF timestamps draw_goto_flash
    // compares against come from.
    g_goto_start_ms = emscripten_get_now();
    request_redraw();
}

// Outlines world-space boxes on the canvas -- one per placement of the cell the
// hierarchy panel has selected (see syncCellHighlight in viewer.js), as a flat
// [minX, minY, maxX, maxY, ...] array. The selected row supplies them: a row
// stands for a cell as one parent places it, so a cell placed 40 times hands
// over 40 boxes and each copy is outlined where it actually sits. Rows whose
// placement count is over the tree's cap (kMaxRowPlacements) pass the single box
// spanning all of them instead, which is all build_hierarchy kept for them.
//
// Non-finite and inverted boxes are dropped individually rather than failing the
// whole call: they can only come from a degenerate cell in the file, and one bad
// placement shouldn't cost the outlines around its sound siblings.
void setCellHighlight(val boxes) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(boxes);
    g_highlight_boxes.clear();
    g_highlight_boxes.reserve(flat.size());
    for (size_t i = 0; i + 3 < flat.size(); i += 4) {
        float min_x = flat[i], min_y = flat[i + 1], max_x = flat[i + 2], max_y = flat[i + 3];
        if (!std::isfinite(min_x) || !std::isfinite(min_y) || !std::isfinite(max_x) ||
            !std::isfinite(max_y)) {
            continue;
        }
        if (min_x > max_x || min_y > max_y) continue;
        g_highlight_boxes.insert(g_highlight_boxes.end(), {min_x, min_y, max_x, max_y});
    }
    request_redraw();
}

// The rest of a multi-selection: `points` every polygon's world x/y pairs
// back to back, `counts` how many pairs each has. Empty arrays clear it.
void setExtraSelections(val points, val counts) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(points);
    std::vector<int> sizes = convertJSArrayToNumberVector<int>(counts);
    g_extra_selection_points.clear();
    g_extra_selection_counts.clear();
    size_t at = 0;
    for (int n : sizes) {
        if (n <= 0 || at + 2 * (size_t)n > flat.size()) break;
        bool finite = true;
        for (size_t k = at; k < at + 2 * (size_t)n; k++) finite = finite && std::isfinite(flat[k]);
        if (finite) {
            g_extra_selection_points.insert(g_extra_selection_points.end(), flat.begin() + at,
                                            flat.begin() + at + 2 * n);
            g_extra_selection_counts.push_back(n);
        }
        at += 2 * (size_t)n;
    }
    request_redraw();
}

// The spotlight's boxes, minX, minY, maxX, maxY each in world µm; an empty
// array turns it off. Non-finite and inverted boxes are dropped.
void setSpotlight(val boxes) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(boxes);
    const bool was_on = !g_spotlight_boxes.empty();
    g_spotlight_boxes.clear();
    for (size_t i = 0; i + 3 < flat.size(); i += 4) {
        const float* b = &flat[i];
        if (!std::isfinite(b[0]) || !std::isfinite(b[1]) || !std::isfinite(b[2]) || !std::isfinite(b[3])) continue;
        if (b[0] > b[2] || b[1] > b[3]) continue;
        g_spotlight_boxes.insert(g_spotlight_boxes.end(), b, b + 4);
    }
    if (was_on || !g_spotlight_boxes.empty()) request_redraw();
}

// What a click would select at the current pick level, outlined while the
// pointer is over it: minX, minY, maxX, maxY in world µm. Any other length,
// or a non-finite or inverted box, takes it down.
void setHoverBox(val box) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(box);
    const bool was_on = g_hover_box_on;
    g_hover_box_on = flat.size() == 4 && std::isfinite(flat[0]) && std::isfinite(flat[1]) &&
                     std::isfinite(flat[2]) && std::isfinite(flat[3]) && flat[0] <= flat[2] && flat[1] <= flat[3];
    if (g_hover_box_on) std::copy(flat.begin(), flat.end(), g_hover_box);
    if (g_hover_box_on || was_on) request_redraw();
}

void clearCellHighlight() {
    if (g_highlight_boxes.empty()) return;
    g_highlight_boxes.clear();
    request_redraw();
}

// The shape a click selected, outlined until cleared: world-space x/y pairs
// as inspectAt returned them, and the slot the shape belongs to. The outline
// is drawn over the layers every frame, including the reprojected ones a drag
// over a large layout draws from the layer cache (see draw_frame), so it stays
// on the shape while the view moves.
void setSelection(val points, int slot) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(points);
    g_selection_points.clear();
    float min_x = HUGE_VALF, min_y = HUGE_VALF, max_x = -HUGE_VALF, max_y = -HUGE_VALF;
    for (size_t i = 0; i + 1 < flat.size(); i += 2) {
        if (!std::isfinite(flat[i]) || !std::isfinite(flat[i + 1])) continue;
        g_selection_points.push_back(flat[i]);
        g_selection_points.push_back(flat[i + 1]);
        min_x = std::min(min_x, flat[i]);
        max_x = std::max(max_x, flat[i]);
        min_y = std::min(min_y, flat[i + 1]);
        max_y = std::max(max_y, flat[i + 1]);
    }
    g_selection_box[0] = min_x;
    g_selection_box[1] = min_y;
    g_selection_box[2] = max_x;
    g_selection_box[3] = max_y;
    g_selection_slot = g_selection_points.empty() ? -1 : slot;
    g_selection_label = false;
    request_redraw();
}

// A text label as the selection: its anchor in world µm, and `box`, the box
// its text is drawn in as pixel offsets from the anchor, as inspectAt
// returned it.
void setLabelSelection(double x, double y, val box, int slot) {
    std::vector<float> flat = convertJSArrayToNumberVector<float>(box);
    g_selection_points.clear();
    g_selection_label = false;
    g_selection_slot = -1;
    if (flat.size() == 4 && std::isfinite(x) && std::isfinite(y) && std::isfinite(flat[0]) &&
        std::isfinite(flat[1]) && std::isfinite(flat[2]) && std::isfinite(flat[3])) {
        g_selection_points = {(float)x, (float)y};
        std::copy(flat.begin(), flat.end(), g_selection_label_box);
        g_selection_label = true;
        g_selection_slot = slot;
    }
    request_redraw();
}

void clearSelection() {
    if (g_selection_points.empty()) return;
    g_selection_points.clear();
    g_selection_slot = -1;
    g_selection_label = false;
    request_redraw();
}

// The layers being drawn right now, bottom first: the order draw_layers walks
// them in, which is what "on top" means for a click. Hidden layers and a slot
// crossfaded fully out are left out, since neither shows anything to click.
val getLayerStack() {
    val result = val::array();
    int index = 0;
    for (const LayerBuffer& layer : g_layers) {
        if (!layer.visible || g_slot_alpha[layer.source] <= 0.0f) continue;
        val entry = val::object();
        entry.set("source", layer.source);
        entry.set("layer", layer.layer);
        entry.set("datatype", layer.datatype);
        result.set(index++, entry);
    }
    return result;
}

// CPU-side marker state summary for headless smoke tests (no GL context
// needed) -- see test/marker-wasm.test.js.
val getMarkerStats() {
    val stats = val::object();
    stats.set("items", (int)g_markers.item_category.size());
    stats.set("polygons", (int)g_markers.poly_counts.size());
    stats.set("edges", (int)g_markers.edge_item_ids.size());
    stats.set("categories", (int)g_marker_categories.size());
    int visible = 0;
    for (const MarkerCategoryGL& c : g_marker_categories) {
        if (c.visible) visible++;
    }
    stats.set("categoriesVisible", visible);
    stats.set("selected", g_selected_marker);
    stats.set("opacity", (double)g_marker_opacity);
    return stats;
}

// The world-space ports collected during the parse (see collect_world_ports),
// crossing from the worker as flat arrays: `xydw` five floats per port (x, y,
// dx, dy, width), `type` one index per port, `typeNames` the index's meaning,
// and the names packed as UTF-8 bytes with an offsets array, as the layers'
// labels are. Colors are settled here from the type's name: the two kinds
// every photonics layout has get the fixed colors, anything else the theme's
// highlight blue.
void setPorts(val data) {
    std::vector<float> xydw = convertJSArrayToNumberVector<float>(data["xydw"]);
    std::vector<uint32_t> types = convertJSArrayToNumberVector<uint32_t>(data["type"]);
    std::vector<uint8_t> chars = convertJSArrayToNumberVector<uint8_t>(data["nameChars"]);
    g_port_name_offsets = convertJSArrayToNumberVector<uint32_t>(data["nameOffsets"]);
    g_port_name_chars.assign(chars.begin(), chars.end());
    g_ports_capped = data["capped"].isTrue();
    val top_count = data["topCount"];
    g_port_top_count = top_count.isNumber() ? (size_t)top_count.as<double>() : 0;

    g_port_types.clear();
    val type_names = data["typeNames"];
    unsigned n_types = type_names["length"].as<unsigned>();
    for (unsigned i = 0; i < n_types; i++) g_port_types.push_back(type_names[i].as<std::string>());
    if (g_port_types.empty()) g_port_types.push_back("");
    g_port_type_colors.clear();
    for (const std::string& t : g_port_types) {
        if (t == "optical") g_port_type_colors.push_back({0.96f, 0.42f, 0.10f});
        else if (t == "electrical") g_port_type_colors.push_back({0.20f, 0.72f, 0.32f});
        else if (t == "placement") g_port_type_colors.push_back({0.55f, 0.55f, 0.58f});
        else g_port_type_colors.push_back(g_highlight_color);
    }

    size_t count = std::min(xydw.size() / 5, types.size());
    g_ports.clear();
    g_ports.reserve(count);
    for (size_t i = 0; i < count; i++) {
        WorldPort p;
        p.x = xydw[i * 5];
        p.y = xydw[i * 5 + 1];
        p.dx = xydw[i * 5 + 2];
        p.dy = xydw[i * 5 + 3];
        p.width = xydw[i * 5 + 4];
        p.type = types[i] < g_port_types.size() ? types[i] : 0;
        g_ports.push_back(p);
    }
    if (g_port_name_offsets.size() != count + 1) {
        // Names that don't line up with the ports are worse than none.
        g_port_name_offsets.clear();
        g_port_name_chars.clear();
    }
    request_redraw();
}

void setShowPorts(bool show) {
    g_show_ports = show;
    request_redraw();
}

val getPortStats() {
    val stats = val::object();
    stats.set("count", (int)g_ports.size());
    stats.set("capped", g_ports_capped);
    stats.set("visible", g_show_ports);
    stats.set("types", (int)g_port_types.size());
    stats.set("drawn", (int)g_ports_drawn);
    stats.set("namesDrawn", (int)g_port_names_drawn);
    stats.set("topCount", (int)g_port_top_count);
    stats.set("nestedHidden", g_nested_ports_hidden);
    // The first few ports, for tests to check the expansion against.
    val sample = val::array();
    for (size_t i = 0; i < g_ports.size() && i < 8; i++) {
        val p = val::object();
        p.set("x", (double)g_ports[i].x);
        p.set("y", (double)g_ports[i].y);
        p.set("dx", (double)g_ports[i].dx);
        p.set("dy", (double)g_ports[i].dy);
        p.set("width", (double)g_ports[i].width);
        p.set("type", g_ports[i].type < g_port_types.size() ? g_port_types[g_ports[i].type] : std::string());
        p.set("name", port_name(i));
        sample.call<void>("push", p);
    }
    stats.set("sample", sample);
    return stats;
}

// Overrides the point saving a cell must show before it is GPU-instanced
// (see kInstanceThreshold), for tests that need a known decision out of a small
// fixture: 0 instances everything placed at least kInstanceMinPlacements times,
// which is what this used to do unconditionally. Takes effect on the next
// parse.
// Overrides the polygon count above which the layer cache is used (see
// kCacheMinPolygons). A huge value turns it off, which is how a test compares
// a reprojected frame against the geometry it stands in for; 0 turns it on for
// a layout small enough to check by eye.
void setCacheMinPolygons(double polygons) {
    g_cache_min_polygons = polygons >= 0.0 ? (uint64_t)polygons : kCacheMinPolygons;
}

void setInstanceThreshold(double polygons) {
    g_instance_threshold = polygons >= 0.0 ? polygons : kInstanceThreshold;
}

// Overrides kMaxWorldPorts, so a test can reach the sampled expansion with a
// small fixture. A negative value restores the default. Takes effect on the
// next parse.
void setMaxWorldPorts(double ports) {
    g_max_world_ports = ports >= 1.0 ? (uint64_t)ports : kMaxWorldPorts;
}

int main() {
    g_gl_ready = init_gl();
    if (!g_gl_ready) return 0;
    emscripten_set_mousedown_callback(kCanvasTarget, nullptr, false, on_mousedown);
    emscripten_set_mousemove_callback(kCanvasTarget, nullptr, false, on_mousemove);
    emscripten_set_mouseup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, on_mouseup);
    emscripten_set_mouseleave_callback(kCanvasTarget, nullptr, false, on_mouseleave);
    emscripten_set_wheel_callback(kCanvasTarget, nullptr, false, on_wheel);
    emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, on_resize);
    resize_canvas();
    return 0;
}

// Whether init_gl() got a WebGL2 context. main() returns silently when it did
// not -- that is what lets the parse worker and headless Node runs use this
// module with no canvas at all -- so viewer.js asks here, and tells the user,
// rather than presenting a canvas nothing will ever draw into.
bool isGlReady() {
    return g_gl_ready;
}

// The teardown for <gds-lens>.destroy(). Two things main() installs outlive
// the viewer's JS otherwise: the mouseup and resize callbacks on *window*, which
// hold this module's JS glue (and through it the whole instance) for the life
// of the page, and the WebGL context, which a browser reclaims only once the
// canvas is collected -- lazily, and not at all while anything still reaches
// the canvas. Both are released here, so a page hitting the per-page context
// cap gets its slot back the moment it asks. A null callback is Emscripten's
// unregister.
void destroyRenderer() {
    if (!g_gl_ready) return;
    emscripten_set_mousedown_callback(kCanvasTarget, nullptr, false, nullptr);
    emscripten_set_mousemove_callback(kCanvasTarget, nullptr, false, nullptr);
    emscripten_set_mouseup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, nullptr);
    emscripten_set_mouseleave_callback(kCanvasTarget, nullptr, false, nullptr);
    emscripten_set_wheel_callback(kCanvasTarget, nullptr, false, nullptr);
    emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, nullptr);
    if (g_frame_handle) {
        emscripten_cancel_animation_frame(g_frame_handle);
        g_frame_handle = 0;
        g_frame_requested = false;
    }
    g_gl_ready = false;
    // Destroying the context releases every GL object with it, so nothing here
    // is deleted by hand -- but the bookkeeping that outlives it is reset, so a
    // re-init does not start out believing it still has a filled cache or the
    // texture bytes that went with it.
    g_cache_filled = false;
    g_cache_stale = false;
    g_cache_tex_bytes = 0;
    g_cache_fbo = 0;
    g_cache_tex = 0;
    g_pattern_tex = 0;
    g_unit_quad_vbo = 0;
    g_small_groups.clear();
    if (g_ctx > 0) {
        emscripten_webgl_destroy_context(g_ctx);
        g_ctx = 0;
    }
}

EMSCRIPTEN_BINDINGS(gdstk_renderer_module) {
    function("parseGdsToLayers", &parseGdsToLayers);
    function("setInstanceThreshold", &setInstanceThreshold);
    function("setMaxWorldPorts", &setMaxWorldPorts);
    function("setCacheMinPolygons", &setCacheMinPolygons);
    function("uploadLayers", &uploadLayers);
    function("showLoadError", &showLoadError);
    function("loadLypText", &loadLypText);
    function("getLayers", &getLayers);
    function("findLabels", &findLabels);
    function("setLayerVisible", &setLayerVisible);
    function("resetView", &reset_view);
    function("getCamera", &getCamera);
    function("setCamera", &setCamera);
    function("setShowInfill", &setShowInfill);
    function("setSolidFill", &setSolidFill);
    function("setShowText", &setShowText);
    function("setMergeMode", &setMergeMode);
    function("setSlotAlpha", &setSlotAlpha);
    function("setSlotTint", &setSlotTint);
    function("clearSlot", &clearSlot);
    function("setDiffHighlight", &setDiffHighlight);
    function("setShowGrid", &setShowGrid);
    function("setTheme", &setTheme);
    function("setMeasureMode", &setMeasureMode);
    function("clearMeasurements", &clearMeasurements);
    function("escapeMeasure", &escapeMeasure);
    function("measurementCount", &measurementCount);
    function("getMeasurements", &getMeasurements);
    function("addMeasurement", &addMeasurement);
    function("setEdgeMode", &setEdgeMode);
    function("setEdgeHover", &setEdgeHover);
    function("pickEdge", &pickEdge);
    function("edgeMeasurementCount", &edgeMeasurementCount);
    function("getEdgeMeasurements", &getEdgeMeasurements);
    function("addEdgeMeasurement", &addEdgeMeasurement);
    function("setMarkers", &setMarkers);
    function("clearMarkers", &clearMarkers);
    function("setMarkerCategoryVisible", &setMarkerCategoryVisible);
    function("setSelectedMarker", &setSelectedMarker);
    function("setMarkerOpacity", &setMarkerOpacity);
    function("zoomToBox", &zoomToBox);
    function("goToPoint", &goToPoint);
    function("flashPoint", &flashPoint);
    function("setCellHighlight", &setCellHighlight);
    function("clearCellHighlight", &clearCellHighlight);
    function("setSelection", &setSelection);
    function("setLabelSelection", &setLabelSelection);
    function("clearSelection", &clearSelection);
    function("getLayerStack", &getLayerStack);
    // Click to inspect, run in a Worker of its own (see inspect.hpp).
    function("inspectLoad", &inspectLoad);
    function("inspectAt", &inspectAt);
    function("setHoverBox", &setHoverBox);
    function("setExtraSelections", &setExtraSelections);
    function("setSpotlight", &setSpotlight);
    function("inspectRestore", &inspectRestore);
    function("inspectRelease", &inspectRelease);
    function("getMarkerStats", &getMarkerStats);
    function("setPorts", &setPorts);
    function("setShowPorts", &setShowPorts);
    function("getPortStats", &getPortStats);
    function("getCoordinateTextAt", &getCoordinateTextAt);
    // For viewer.js's ResizeObserver: the element can change size without the
    // window doing anything (a flex layout reflowing, a panel opening, a card
    // grid rewrapping), and the window resize event says nothing about that.
    function("resizeCanvas", &resize_canvas);
    // See the two functions above main()'s bindings: one tells viewer.js
    // whether there is a context to draw into, the other gives it back.
    function("isGlReady", &isGlReady);
    function("destroyRenderer", &destroyRenderer);
}
