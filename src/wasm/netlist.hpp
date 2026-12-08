// Connectivity from a layout's ports: which placed cells in a cell connect to
// which, read from where their ports meet.
//
// A layout written by the common Python layout tools declares each cell's
// ports (see kfactory_ports.hpp): a name, a position, the direction it faces
// and a width. Two placements in the same parent connect where a port of one
// sits on a port of the other, facing the opposite way, with the same width.
// A port of the parent itself that sits on a placement's port, facing the
// same way, is where that placement connects to the outside. That is all
// this reads: there is no extraction from the geometry, so it says what the
// ports say and nothing about whether the shapes actually touch.
//
// One level at a time: a cell's result covers its own placements, not what
// is inside them. No GL, no DOM and no embind here; renderer.cpp feeds it
// from the parse, and the tests can drive it headlessly.
#ifndef GDS_LENS_NETLIST_HPP
#define GDS_LENS_NETLIST_HPP

#include <string>
#include <vector>

namespace netlist {

struct Port {
    std::string name;
    std::string type;
    // In the frame of the cell that declares it, in µm; angle in degrees
    // counterclockwise from +x; width 0 when unknown.
    double x = 0.0, y = 0.0, angle = 0.0, width = 0.0;
};

// One placement in the parent: its placed cell (an index into the caller's
// cell list), the name the layout gives it ("" for none), the 2x3 affine
// from the placed cell's frame into the parent's (a, b, c, d, tx, ty, column
// vector convention), the placement's box in the parent's frame (min x, min
// y, max x, max y), and the placed cell's ports in its own frame.
struct Instance {
    int cell = -1;
    std::string name;
    double xform[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    double box[4] = {0.0, 0.0, 0.0, 0.0};
    const std::vector<Port>* ports = nullptr;
};

// A port of a placement (instance >= 0), or of the parent itself (instance
// -1, port an index into the parent's own ports).
struct End {
    int instance = -1;
    int port = -1;
};

struct Result {
    std::vector<std::pair<End, End>> connections;
    std::vector<End> unconnected;
};

// Matches every placement's ports against each other and against the
// parent's own. Positions match within `tolerance` µm (a database unit or
// so), directions within a fraction of a degree, widths within `tolerance`
// when both are known.
Result connect(const std::vector<Instance>& instances, const std::vector<Port>* own_ports, double tolerance);

// The whole thing as JSON for the viewer: instances (cell, name, xform, box,
// and each port placed in the parent's frame), the parent's own pins, the
// connections as [instance, port, instance, port] (instance -1 for a pin) and
// the unconnected ports as [instance, port]. `truncated` says the parent had
// more placements than were matched, in which case only `instances` is
// meaningful.
std::string encode(const std::vector<Instance>& instances, const std::vector<Port>* own_ports,
                   const Result& result, bool truncated);

}  // namespace netlist

#endif
