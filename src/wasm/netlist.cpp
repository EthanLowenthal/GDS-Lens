#include "netlist.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace netlist {

namespace {

// A port carried into the parent's frame.
struct Placed {
    End end;
    double x, y;
    // Unit vector the port faces.
    double dx, dy;
    double width;
};

Placed place(const Instance& inst, int index, const Port& p) {
    const double* m = inst.xform;
    Placed out;
    out.end = {index, -1};
    out.x = m[0] * p.x + m[1] * p.y + m[4];
    out.y = m[2] * p.x + m[3] * p.y + m[5];
    const double a = p.angle * M_PI / 180.0;
    const double ux = std::cos(a), uy = std::sin(a);
    double vx = m[0] * ux + m[1] * uy, vy = m[2] * ux + m[3] * uy;
    const double len = std::hypot(vx, vy);
    if (len > 0.0) {
        vx /= len;
        vy /= len;
    }
    out.dx = vx;
    out.dy = vy;
    // A magnified placement widens its ports with it.
    const double det = std::fabs(m[0] * m[3] - m[1] * m[2]);
    out.width = p.width * std::sqrt(det);
    return out;
}

// About a third of a degree.
constexpr double kFacing = 0.99998;

bool widths_match(double a, double b, double tolerance) {
    return a <= 0.0 || b <= 0.0 || std::fabs(a - b) <= tolerance;
}

void append_escaped(std::string& out, const std::string& text) {
    out.push_back('"');
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    out.push_back('"');
}

void append_number(std::string& out, double v) {
    if (!std::isfinite(v)) {
        out += "0";
        return;
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.9g", v);
    out += buf;
}

void append_port(std::string& out, const Port& p, double x, double y, double angle) {
    out += "{\"name\":";
    append_escaped(out, p.name);
    out += ",\"type\":";
    append_escaped(out, p.type);
    out += ",\"x\":";
    append_number(out, x);
    out += ",\"y\":";
    append_number(out, y);
    out += ",\"angle\":";
    append_number(out, angle);
    out += ",\"width\":";
    append_number(out, p.width);
    out += "}";
}

}  // namespace

Result connect(const std::vector<Instance>& instances, const std::vector<Port>* own_ports, double tolerance) {
    tolerance = std::max(tolerance, 1e-9);
    std::vector<Placed> placed;
    for (size_t i = 0; i < instances.size(); i++) {
        const Instance& inst = instances[i];
        if (!inst.ports) continue;
        for (size_t k = 0; k < inst.ports->size(); k++) {
            Placed p = place(inst, (int)i, (*inst.ports)[k]);
            p.end.port = (int)k;
            placed.push_back(p);
        }
    }

    // Bins a few tolerances wide; a match can sit across a bin edge, so each
    // port looks in its own bin and the eight around it.
    const double bin = tolerance * 4.0;
    auto key = [bin](long long bx, long long by) { return (uint64_t)(bx * 73856093LL) ^ (uint64_t)(by * 19349663LL); };
    std::unordered_map<uint64_t, std::vector<size_t>> bins;
    for (size_t i = 0; i < placed.size(); i++) {
        bins[key((long long)std::floor(placed[i].x / bin), (long long)std::floor(placed[i].y / bin))].push_back(i);
    }

    Result result;
    std::vector<bool> connected(placed.size(), false);
    for (size_t i = 0; i < placed.size(); i++) {
        const Placed& a = placed[i];
        const long long bx = (long long)std::floor(a.x / bin), by = (long long)std::floor(a.y / bin);
        for (long long ox = -1; ox <= 1; ox++) {
            for (long long oy = -1; oy <= 1; oy++) {
                auto it = bins.find(key(bx + ox, by + oy));
                if (it == bins.end()) continue;
                for (size_t j : it->second) {
                    // Each pair once, and never a placement with itself.
                    if (j <= i) continue;
                    const Placed& b = placed[j];
                    if (b.end.instance == a.end.instance) continue;
                    if (std::fabs(a.x - b.x) > tolerance || std::fabs(a.y - b.y) > tolerance) continue;
                    if (a.dx * b.dx + a.dy * b.dy > -kFacing) continue;
                    if (!widths_match(a.width, b.width, tolerance)) continue;
                    result.connections.push_back({a.end, b.end});
                    connected[i] = connected[j] = true;
                }
            }
        }
    }

    // The parent's own ports: where a placement's port faces out through it.
    std::vector<bool> pin_used(own_ports ? own_ports->size() : 0, false);
    if (own_ports) {
        for (size_t k = 0; k < own_ports->size(); k++) {
            const Port& pin = (*own_ports)[k];
            const double a = pin.angle * M_PI / 180.0;
            const double ux = std::cos(a), uy = std::sin(a);
            const long long bx = (long long)std::floor(pin.x / bin), by = (long long)std::floor(pin.y / bin);
            for (long long ox = -1; ox <= 1; ox++) {
                for (long long oy = -1; oy <= 1; oy++) {
                    auto it = bins.find(key(bx + ox, by + oy));
                    if (it == bins.end()) continue;
                    for (size_t j : it->second) {
                        const Placed& b = placed[j];
                        if (std::fabs(pin.x - b.x) > tolerance || std::fabs(pin.y - b.y) > tolerance) continue;
                        if (ux * b.dx + uy * b.dy < kFacing) continue;
                        if (!widths_match(pin.width, b.width, tolerance)) continue;
                        result.connections.push_back({End{-1, (int)k}, b.end});
                        connected[j] = true;
                        pin_used[k] = true;
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < placed.size(); i++) {
        if (!connected[i]) result.unconnected.push_back(placed[i].end);
    }
    for (size_t k = 0; k < pin_used.size(); k++) {
        if (!pin_used[k]) result.unconnected.push_back(End{-1, (int)k});
    }
    return result;
}

std::string encode(const std::vector<Instance>& instances, const std::vector<Port>* own_ports,
                   const Result& result, bool truncated) {
    std::string out = "{\"truncated\":";
    out += truncated ? "true" : "false";
    out += ",\"instances\":[";
    for (size_t i = 0; i < instances.size(); i++) {
        const Instance& inst = instances[i];
        if (i) out.push_back(',');
        out += "{\"cell\":";
        out += std::to_string(inst.cell);
        out += ",\"name\":";
        append_escaped(out, inst.name);
        out += ",\"xform\":[";
        for (int k = 0; k < 6; k++) {
            if (k) out.push_back(',');
            append_number(out, inst.xform[k]);
        }
        out += "],\"box\":[";
        for (int k = 0; k < 4; k++) {
            if (k) out.push_back(',');
            append_number(out, inst.box[k]);
        }
        out += "],\"ports\":[";
        if (inst.ports) {
            for (size_t k = 0; k < inst.ports->size(); k++) {
                if (k) out.push_back(',');
                const Port& p = (*inst.ports)[k];
                Placed placed = place(inst, (int)i, p);
                double angle = std::atan2(placed.dy, placed.dx) * 180.0 / M_PI;
                angle = std::round(angle * 1e6) / 1e6;
                if (angle < 0.0) angle += 360.0;
                if (angle >= 360.0) angle -= 360.0;
                append_port(out, p, placed.x, placed.y, angle);
            }
        }
        out += "]}";
    }
    out += "],\"pins\":[";
    if (own_ports) {
        for (size_t k = 0; k < own_ports->size(); k++) {
            if (k) out.push_back(',');
            const Port& p = (*own_ports)[k];
            append_port(out, p, p.x, p.y, p.angle);
        }
    }
    out += "],\"connections\":[";
    if (!truncated) {
        for (size_t i = 0; i < result.connections.size(); i++) {
            const auto& c = result.connections[i];
            if (i) out.push_back(',');
            out += "[" + std::to_string(c.first.instance) + "," + std::to_string(c.first.port) + "," +
                   std::to_string(c.second.instance) + "," + std::to_string(c.second.port) + "]";
        }
    }
    out += "],\"unconnected\":[";
    if (!truncated) {
        for (size_t i = 0; i < result.unconnected.size(); i++) {
            const End& e = result.unconnected[i];
            if (i) out.push_back(',');
            out += "[" + std::to_string(e.instance) + "," + std::to_string(e.port) + "]";
        }
    }
    out += "]}";
    return out;
}

}  // namespace netlist
