// Connectivity from the layout's ports, as the panel and the schematic show
// it: the per-cell result the parse builds (see netlist.hpp, carried as JSON
// on each hierarchy cell as `netlist`) turned into edges between the parts
// that matter, with routing in between folded away.
//
// A cell full of waveguides is mostly routing: straights, bends and tapers,
// each with two ports, chained end to end between the components they join.
// Listing every one of those joints buries the few connections that say what
// the circuit is, so a chain of routing placements becomes one edge from the
// component (or pin) at one end to the one at the other, carrying the
// placements it went through. Routing is recognized by its cell's name and
// its two ports; anything else is a component, however simple.
//
// Nothing here touches the DOM or the wasm module.

// Cell names the common photonics and layout libraries give their routing
// pieces, matched at the start of the name.
const ROUTING_NAME = /^(straight|bend|euler|arc|taper|wire|route|waveguide|wg_|transition|via_stack_corner)/i;

// Parses a cell's `netlist` JSON, or null when it has none or it does not
// parse.
function parseNetlist(json) {
    if (typeof json !== "string" || json === "") return null;
    try {
        const net = JSON.parse(json);
        return net && Array.isArray(net.instances) ? net : null;
    } catch {
        return null;
    }
}

// Cell names longer than this are taken to be generated (a component name
// followed by its settings, a module path and a hash) and are listed by
// their first word.
const MAX_CELL_LABEL = 24;

// A cell's name as a label: its words up to the first setting (a word with a
// digit in it, after the first) or module path (a long run of letters), so
// "mzi" for "mzi_gdsfactorypcomponentspmzispmzi_DL10_LY2_LX0p1_Bbend_7527f8b6"
// and "phase_shifter_heater" for "phase_shifter_heater_L100_W2". The name
// itself when it is short or there is nothing to cut.
function shortCellName(name) {
    if (name.length <= MAX_CELL_LABEL) return name;
    const words = name.split("_");
    const kept = [words[0]];
    for (const word of words.slice(1)) {
        if (word === "" || /\d/.test(word) || word.length > 12) break;
        kept.push(word);
    }
    const short = kept.join("_");
    return short.length > 0 && short.length < name.length ? short : name;
}

// What an instance is called in a list: its own name, else its cell's
// (shortened) name, numbered when several placements would get the same one.
function instanceLabels(net, cells) {
    const base = net.instances.map((inst) => {
        if (inst.name) return null;
        return shortCellName((cells[inst.cell] && cells[inst.cell].name) || `cell ${inst.cell}`);
    });
    const totals = new Map();
    for (const name of base) if (name !== null) totals.set(name, (totals.get(name) || 0) + 1);
    const seen = new Map();
    return net.instances.map((inst, i) => {
        if (inst.name) return inst.name;
        const name = base[i];
        if (totals.get(name) === 1) return name;
        const n = (seen.get(name) || 0) + 1;
        seen.set(name, n);
        return `${name} #${n}`;
    });
}

function isRouting(net, cells, index) {
    const inst = net.instances[index];
    const cell = cells[inst.cell];
    return inst.ports.length === 2 && !!cell && ROUTING_NAME.test(cell.name || "");
}

// The edges of a cell's connectivity with routing folded away. Each edge is
// { a, b, via }: a and b are ends, { instance, port } (instance -1 for one of
// the cell's own pins), b null when the chain runs out without reaching a
// component or pin; via is the routing placements in between, in order.
// Also returns the components (non-routing instances) and the unconnected
// ends of components and pins.
function connectivityEdges(net, cells) {
    const key = (end) => `${end.instance}:${end.port}`;
    const links = new Map();
    const link = (from, to) => {
        const list = links.get(key(from)) || [];
        list.push(to);
        links.set(key(from), list);
    };
    for (const [ai, ap, bi, bp] of net.connections || []) {
        const a = { instance: ai, port: ap }, b = { instance: bi, port: bp };
        link(a, b);
        link(b, a);
    }
    const routing = net.instances.map((_, i) => isRouting(net, cells, i));
    const isEnd = (end) => end.instance < 0 || !routing[end.instance];

    const edges = [];
    const done = new Set();
    const starts = [];
    for (let k = 0; k < (net.pins || []).length; k++) starts.push({ instance: -1, port: k });
    net.instances.forEach((inst, i) => {
        if (routing[i]) return;
        inst.ports.forEach((_, p) => starts.push({ instance: i, port: p }));
    });
    for (const start of starts) {
        for (const first of links.get(key(start)) || []) {
            const via = [];
            let at = first;
            let end = null;
            // Walk through routing: in one port, out the other, on to what
            // that one meets. A loop of routing ends the walk.
            const visited = new Set();
            while (at) {
                if (isEnd(at)) {
                    end = at;
                    break;
                }
                if (visited.has(at.instance)) break;
                visited.add(at.instance);
                via.push(at.instance);
                const out = { instance: at.instance, port: at.port === 0 ? 1 : 0 };
                const next = (links.get(key(out)) || [])[0];
                at = next || null;
            }
            const id = end
                ? [key(start), key(end)].sort().join("|") + `|${via.slice().sort((x, y) => x - y).join(",")}`
                : `${key(start)}|open|${via.join(",")}`;
            if (done.has(id)) continue;
            done.add(id);
            edges.push({ a: start, b: end, via });
        }
    }
    const unconnected = (net.unconnected || [])
        .map(([instance, port]) => ({ instance, port }))
        .filter((end) => isEnd(end));
    const components = net.instances.map((_, i) => i).filter((i) => !routing[i]);
    return { edges, unconnected, components, routing };
}

// "s1.o2", or the pin's own name for one of the cell's pins.
function endLabel(net, labels, end) {
    if (!end) return "(open)";
    if (end.instance < 0) return (net.pins[end.port] && net.pins[end.port].name) || `pin ${end.port}`;
    const port = net.instances[end.instance].ports[end.port];
    return `${labels[end.instance]}.${port ? port.name : end.port}`;
}

export { parseNetlist, instanceLabels, connectivityEdges, endLabel, shortCellName, ROUTING_NAME };
