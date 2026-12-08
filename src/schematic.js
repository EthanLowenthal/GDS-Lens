// A drawn schematic of one cell's connectivity from its ports (see
// connectivity.js): a box per component, placed where it sits in the layout
// and pushed apart until no two overlap, a tag per pin of the cell pointing
// the way it faces, a port per side it faces with its name inside the box,
// and a right-angled line per connection, routing folded away. Lines that
// would share a vertical run are moved into lanes of their own. This file
// only computes where everything goes; viewer.js draws it as SVG. Nothing
// here touches the DOM or the wasm module.

import { instanceLabels, connectivityEdges, shortCellName } from "./connectivity.js";

// The colors the canvas draws ports in (see setPorts in renderer.cpp), by
// port type.
const PORT_COLORS = { optical: "#f56b1a", electrical: "#33b852", placement: "#8c8c94" };
const OTHER_PORT_COLOR = "#4a90e2";
function portColor(type) {
    return PORT_COLORS[type] || OTHER_PORT_COLOR;
}

// The side of a box a port facing `angle` degrees sits on.
function sideOf(angle) {
    const a = ((angle % 360) + 360) % 360;
    if (a >= 315 || a < 45) return "right";
    if (a < 135) return "top";
    if (a < 225) return "left";
    return "bottom";
}

// Units the layout is scaled into before the boxes are placed, so a box's own
// size (in the same units) reads the same whatever the layout's extent: wider
// with more parts to place, about the panel's shape. Each axis is scaled on
// its own: a schematic keeps the layout's arrangement, not its proportions.
const spanFor = (count) => {
    const x = Math.min(1200, 100 + 110 * Math.sqrt(count));
    return [x, x * 0.55];
};
// Labels longer than this are cut, with the whole name in the tooltip.
const MAX_LABEL = 22;
const STUB = 12;
const GAP = 28;
// Space between two ports on one side, and between two parallel lanes.
const PORT_PITCH = 16;
const LANE = 7;
// Rough text widths, in SVG units, of the fonts viewer.css draws with.
const TITLE_CHAR = 6.6;
const SUB_CHAR = 5.4;
const PORT_CHAR = 5.6;
const PIN_H = 20;
const PIN_TIP = 8;
const CORNER = 6;

const shorten = (text, max = MAX_LABEL) => (text.length > max ? `${text.slice(0, max - 1)}…` : text);

// An SVG path through right-angled points, its corners rounded.
function roundedPath(points, radius = CORNER) {
    const pts = points.filter((p, k) => k === 0 || p[0] !== points[k - 1][0] || p[1] !== points[k - 1][1]);
    if (pts.length < 2) return "";
    let d = `M${pts[0][0]},${pts[0][1]}`;
    for (let k = 1; k < pts.length - 1; k++) {
        const [px, py] = pts[k - 1], [x, y] = pts[k], [nx, ny] = pts[k + 1];
        const inLen = Math.hypot(x - px, y - py), outLen = Math.hypot(nx - x, ny - y);
        const r = Math.min(radius, inLen / 2, outLen / 2);
        if (r <= 0.01) {
            d += ` L${x},${y}`;
            continue;
        }
        const ax = x - ((x - px) / inLen) * r, ay = y - ((y - py) / inLen) * r;
        const bx = x + ((nx - x) / outLen) * r, by = y + ((ny - y) / outLen) * r;
        d += ` L${ax},${ay} Q${x},${y} ${bx},${by}`;
    }
    const last = pts[pts.length - 1];
    return `${d} L${last[0]},${last[1]}`;
}

// Lays out a cell's schematic. `net` is its parsed netlist, `cells` the
// hierarchy's cells. Returns { nodes, edges, types, viewBox } in SVG units
// (y down):
// - each node { id, kind ("component" or "pin"), label (cut to fit), name (in
//   full), sub (the cell's name, cut, for a component whose label is not
//   already that), cell (its cell's name, for a component), instance (index
//   into net.instances, or -1), box (the placement's box in the layout, or
//   null), x, y, w, h, outline (for a pin: its tag's points), ports }
// - each port { name, type, color, side, x, y, sx, sy, connected }, with
//   (sx, sy) the stub's outer end
// - each edge { points: [[x, y], ...], d (the rounded path), color, via:
//   [labels], boxes: [the layout boxes it runs through], ends: [node ids] }
// - types: the port types present, for a legend.
function layoutSchematic(net, cells) {
    const labels = instanceLabels(net, cells);
    const { edges, components } = connectivityEdges(net, cells);

    // The layout's extent over what is drawn: components and pins.
    let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
    const grow = (x, y) => {
        minX = Math.min(minX, x);
        maxX = Math.max(maxX, x);
        minY = Math.min(minY, y);
        maxY = Math.max(maxY, y);
    };
    const center = (box) => [(box[0] + box[2]) / 2, (box[1] + box[3]) / 2];
    for (const i of components) grow(...center(net.instances[i].box));
    for (const pin of net.pins || []) grow(pin.x, pin.y);
    const [SPAN_X, SPAN_Y] = spanFor(components.length + (net.pins || []).length);
    if (!Number.isFinite(minX)) return { nodes: [], edges: [], types: [], viewBox: [0, 0, SPAN_X, SPAN_Y] };
    // An axis with no extent (everything in a row) takes the other's scale.
    const dx = maxX - minX, dy = maxY - minY;
    let sx = dx > 1e-9 ? SPAN_X / dx : 0, sy = dy > 1e-9 ? SPAN_Y / dy : 0;
    if (!sx) sx = sy || 1;
    if (!sy) sy = sx;
    const toSvg = (x, y) => [(x - minX) * sx, (maxY - y) * sy];

    const nodes = [];
    const nodeOf = new Map();
    const types = new Set();
    const portList = (ports) => ports.map((p) => {
        types.add(p.type || "other");
        return { name: p.name, type: p.type, color: portColor(p.type), side: sideOf(p.angle), connected: false,
                 lx: p.x, ly: p.y };
    });
    const longest = (list) => list.reduce((m, p) => Math.max(m, p.name.length), 0);
    for (const i of components) {
        const inst = net.instances[i];
        const label = shorten(labels[i]);
        const cellName = (cells[inst.cell] || {}).name || "";
        // A named placement shows its cell under the name; an unnamed one is
        // labelled with its cell already.
        const sub = inst.name && cellName ? shorten(shortCellName(cellName), 26) : "";
        const ports = portList(inst.ports);
        const on = (side) => ports.filter((p) => p.side === side);
        // Wide enough for the names and the port names inside each side,
        // tall enough for the ports down each side.
        const sideText = (longest(on("left")) + longest(on("right"))) * PORT_CHAR + 12;
        const w = Math.max(64, label.length * TITLE_CHAR + 20 + sideText * 0.9, sub.length * SUB_CHAR + 20 + sideText * 0.9,
                           PORT_PITCH * Math.max(on("top").length, on("bottom").length) + 16 +
                           longest([...on("top"), ...on("bottom")]) * PORT_CHAR);
        const textH = sub ? 34 : 24;
        const h = Math.max(textH + (on("top").length ? 12 : 0) + (on("bottom").length ? 12 : 0),
                           PORT_PITCH * Math.max(on("left").length, on("right").length) + 12);
        const [cx, cy] = toSvg(...center(inst.box));
        nodeOf.set(`i${i}`, nodes.length);
        nodes.push({ id: `i${i}`, kind: "component", label, name: labels[i], sub, cell: cellName,
                     instance: i, box: inst.box, x: cx - w / 2, y: cy - h / 2, w, h, ports });
    }
    (net.pins || []).forEach((pin, k) => {
        const [cx, cy] = toSvg(pin.x, pin.y);
        const label = shorten(pin.name);
        const w = Math.max(30, label.length * PORT_CHAR + 14) + PIN_TIP, h = PIN_H;
        nodeOf.set(`p${k}`, nodes.length);
        // A pin faces out of the cell, so what it connects to is behind it:
        // its port is on the side away from the way it faces, and its tag
        // points the way it faces.
        const ports = portList([{ ...pin, angle: pin.angle + 180 }]);
        nodes.push({ id: `p${k}`, kind: "pin", label, name: pin.name, sub: "", cell: "", instance: -1, box: null,
                     x: cx - w / 2, y: cy - h / 2, w, h, ports, facing: sideOf(pin.angle) });
    });

    // Push apart until nothing overlaps (with a gap): each overlapping pair
    // moves apart along the axis it overlaps least on, half each.
    for (let round = 0; round < 300; round++) {
        let moved = false;
        for (let a = 0; a < nodes.length; a++) {
            for (let b = a + 1; b < nodes.length; b++) {
                const A = nodes[a], B = nodes[b];
                const ox = Math.min(A.x + A.w, B.x + B.w) + GAP - Math.max(A.x, B.x);
                const oy = Math.min(A.y + A.h, B.y + B.h) + GAP - Math.max(A.y, B.y);
                if (ox <= 0 || oy <= 0) continue;
                moved = true;
                if (ox < oy) {
                    const dir = A.x + A.w / 2 <= B.x + B.w / 2 ? -1 : 1;
                    A.x += dir * ox / 2;
                    B.x -= dir * ox / 2;
                } else {
                    const dir = A.y + A.h / 2 <= B.y + B.h / 2 ? -1 : 1;
                    A.y += dir * oy / 2;
                    B.y -= dir * oy / 2;
                }
            }
        }
        if (!moved) break;
    }

    // A pin's tag: a box with a point on the side it faces.
    for (const node of nodes) {
        if (node.kind !== "pin") continue;
        const { x, y, w, h } = node;
        const t = PIN_TIP;
        node.outline = {
            right: [[x, y], [x + w - t, y], [x + w, y + h / 2], [x + w - t, y + h], [x, y + h]],
            left: [[x + t, y], [x + w, y], [x + w, y + h], [x + t, y + h], [x, y + h / 2]],
            top: [[x, y + t], [x + w / 2, y], [x + w, y + t], [x + w, y + h], [x, y + h]],
            bottom: [[x, y], [x + w, y], [x + w, y + h - t], [x + w / 2, y + h], [x, y + h - t]]
        }[node.facing];
    }

    // Ports spread evenly along their side, at a whole pitch, each with a
    // stub outward, in the order they sit in the layout along that side (top
    // to bottom, left to right), so lines to them do not cross for nothing.
    for (const node of nodes) {
        for (const side of ["left", "right", "top", "bottom"]) {
            const on = node.ports.filter((p) => p.side === side);
            on.sort(side === "left" || side === "right" ? (p, q) => (q.ly || 0) - (p.ly || 0)
                : (p, q) => (p.lx || 0) - (q.lx || 0));
            const along = side === "left" || side === "right" ? node.h : node.w;
            const pitch = Math.min(PORT_PITCH * (side === "top" || side === "bottom" ? 2 : 1), along / (on.length || 1));
            on.forEach((p, k) => {
                const offset = along / 2 + (k - (on.length - 1) / 2) * pitch;
                if (side === "left" || side === "right") {
                    p.x = side === "left" ? node.x : node.x + node.w;
                    p.y = node.y + offset;
                    p.sx = p.x + (side === "left" ? -STUB : STUB);
                    p.sy = p.y;
                } else {
                    p.x = node.x + offset;
                    p.y = side === "top" ? node.y : node.y + node.h;
                    p.sx = p.x;
                    p.sy = p.y + (side === "top" ? -STUB : STUB);
                }
            });
        }
    }

    const portAt = (end) => {
        if (!end) return null;
        const node = nodes[nodeOf.get(end.instance < 0 ? `p${end.port}` : `i${end.instance}`)];
        return node ? node.ports[end.instance < 0 ? 0 : end.port] : null;
    };
    const nodeId = (end) => (end.instance < 0 ? `p${end.port}` : `i${end.instance}`);
    const lines = [];
    // Vertical (or, for lines between top and bottom ports, horizontal) runs
    // already taken: [position, from, to]. A run that would lie on top of one
    // of these moves over a lane.
    const runs = { x: [], y: [] };
    const claim = (axis, at, from, to) => {
        const lo = Math.min(from, to) - LANE, hi = Math.max(from, to) + LANE;
        let pos = at;
        for (let k = 1; k < 40; k++) {
            if (!runs[axis].some(([p, a, b]) => Math.abs(p - pos) < LANE && a < hi && b > lo)) break;
            pos = at + Math.ceil(k / 2) * LANE * (k % 2 ? 1 : -1);
        }
        runs[axis].push([pos, lo, hi]);
        return pos;
    };
    const instBox = (i) => net.instances[i].box;
    for (const edge of edges) {
        const a = portAt(edge.a), b = portAt(edge.b);
        if (!a || !b) continue;
        a.connected = true;
        b.connected = true;
        // Out of each stub, then across: along x first when either end
        // leaves sideways, else along y. Ends level with each other join
        // straight.
        const sideways = a.side === "left" || a.side === "right" || b.side === "left" || b.side === "right";
        const na = nodes[nodeOf.get(nodeId(edge.a))], nb = nodes[nodeOf.get(nodeId(edge.b))];
        let points;
        const horizontalEnds = (a.side === "left" || a.side === "right") && (b.side === "left" || b.side === "right");
        // Which way each end leaves: +1 right, -1 left.
        const dirA = a.side === "right" ? 1 : -1, dirB = b.side === "right" ? 1 : -1;
        if (horizontalEnds && dirA === dirB) {
            // Both leave the same way: out past the further stub and back.
            const reach = dirA > 0 ? Math.max(a.sx, b.sx) : Math.min(a.sx, b.sx);
            const x = claim("x", reach, a.sy, b.sy);
            points = [[a.x, a.y], [a.sx, a.sy], [x, a.sy], [x, b.sy], [b.sx, b.sy], [b.x, b.y]];
        } else if (horizontalEnds && (b.sx - a.sx) * dirA < 0) {
            // They face away from each other: around, through the gap
            // between the two boxes (or under both when they share rows).
            const upper = na.y <= nb.y ? na : nb, lower = upper === na ? nb : na;
            const gapY = lower.y > upper.y + upper.h ? (upper.y + upper.h + lower.y) / 2
                : Math.max(na.y + na.h, nb.y + nb.h) + GAP / 2;
            const y = claim("y", gapY, a.sx, b.sx);
            points = [[a.x, a.y], [a.sx, a.sy], [a.sx, y], [b.sx, y], [b.sx, b.sy], [b.x, b.y]];
        } else if (sideways) {
            if (Math.abs(a.sy - b.sy) < 0.5) {
                points = [[a.x, a.y], [a.sx, a.sy], [b.sx, b.sy], [b.x, b.y]];
            } else {
                const mid = claim("x", (a.sx + b.sx) / 2, a.sy, b.sy);
                points = [[a.x, a.y], [a.sx, a.sy], [mid, a.sy], [mid, b.sy], [b.sx, b.sy], [b.x, b.y]];
            }
        } else if (Math.abs(a.sx - b.sx) < 0.5) {
            points = [[a.x, a.y], [a.sx, a.sy], [b.sx, b.sy], [b.x, b.y]];
        } else {
            const mid = claim("y", (a.sy + b.sy) / 2, a.sx, b.sx);
            points = [[a.x, a.y], [a.sx, a.sy], [a.sx, mid], [b.sx, mid], [b.sx, b.sy], [b.x, b.y]];
        }
        const placements = [edge.a.instance, edge.b.instance, ...edge.via].filter((i) => i >= 0);
        lines.push({ points, d: roundedPath(points), color: a.color, via: edge.via.map((i) => labels[i]),
                     boxes: placements.map(instBox), ends: [nodeId(edge.a), nodeId(edge.b)] });
    }

    let vx0 = Infinity, vy0 = Infinity, vx1 = -Infinity, vy1 = -Infinity;
    for (const node of nodes) {
        vx0 = Math.min(vx0, node.x - STUB - 8);
        vy0 = Math.min(vy0, node.y - STUB - 8);
        vx1 = Math.max(vx1, node.x + node.w + STUB + 8);
        vy1 = Math.max(vy1, node.y + node.h + STUB + 8);
    }
    for (const line of lines) {
        for (const [x, y] of line.points) {
            vx0 = Math.min(vx0, x - 8);
            vy0 = Math.min(vy0, y - 8);
            vx1 = Math.max(vx1, x + 8);
            vy1 = Math.max(vy1, y + 8);
        }
    }
    return { nodes, edges: lines, types: [...types], viewBox: [vx0, vy0, vx1 - vx0, vy1 - vy0] };
}

// Whether two laid-out boxes overlap, for the tests.
function overlaps(a, b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

export { layoutSchematic, portColor, sideOf, overlaps, roundedPath };
