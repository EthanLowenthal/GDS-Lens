// Connectivity from the layout's ports: the per-cell matching the parse does
// (netlist.hpp, through the wasm), the folding of routing chains into single
// edges (connectivity.js), and the Connections panel in a browser.
import test from "node:test";
import assert from "node:assert";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { parseNetlist, instanceLabels, connectivityEdges, endLabel, shortCellName } from "../src/connectivity.js";
import { layoutSchematic, overlaps, sideOf } from "../src/schematic.js";
import { loadModule, skip as wasmSkip } from "./wasm-build.js";
import { chromium, defaultVariant, withPayload } from "./payload.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));

// A hand-written netlist: pin "in" -> straight -> bend -> MMI.o1; MMI.o2 ->
// pin "out" directly; MMI.o3 meets nothing.
const pin = (name, x = 0, y = 0, angle = 0) => ({ name, type: "optical", x, y, angle, width: 0.5 });
const CELLS = [{ name: "straight_L10" }, { name: "bend_euler_R10" }, { name: "mmi1x2" }, { name: "TOP" }];
const NET = {
    truncated: false,
    instances: [
        { cell: 0, name: "", xform: [1, 0, 0, 1, 0, 0], box: [0, 0, 10, 1], ports: [pin("o1"), pin("o2")] },
        { cell: 1, name: "", xform: [1, 0, 0, 1, 0, 0], box: [10, 0, 20, 10], ports: [pin("o1"), pin("o2")] },
        { cell: 2, name: "splitter", xform: [1, 0, 0, 1, 0, 0], box: [20, 0, 30, 10],
          ports: [pin("o1"), pin("o2"), pin("o3")] }
    ],
    pins: [pin("in"), pin("out")],
    connections: [[-1, 0, 0, 0], [0, 1, 1, 0], [1, 1, 2, 0], [2, 1, -1, 1]],
    unconnected: [[2, 2]]
};

const describe = (net, cells) => {
    const labels = instanceLabels(net, cells);
    const { edges, unconnected } = connectivityEdges(net, cells);
    return {
        edges: edges.map((e) => `${endLabel(net, labels, e.a)} -> ${endLabel(net, labels, e.b)}` +
                                ` [${e.via.map((i) => labels[i]).join(",")}]`),
        unconnected: unconnected.map((e) => endLabel(net, labels, e))
    };
};

test("connectivity: routing chains fold into one edge between components and pins", () => {
    assert.deepStrictEqual(describe(NET, CELLS), {
        edges: ["in -> splitter.o1 [straight_L10,bend_euler_R10]", "out -> splitter.o2 []"],
        unconnected: ["splitter.o3"]
    });
    assert.strictEqual(parseNetlist("not json"), null);
    assert.strictEqual(parseNetlist(undefined), null);
});

test("connectivity: unnamed placements of generated cells get short labels", () => {
    const long = "mzi_gdsfactorypcomponentspmzispmzi_DL10_LY2_LX0p1_Bbend_7527f8b6";
    const cells = [{ name: long }, { name: long + "x" }, { name: "mmi1x2" }, { name: "a".repeat(30) }];
    const inst = (cell, name = "") => ({ cell, name, xform: [1, 0, 0, 1, 0, 0], box: [0, 0, 1, 1], ports: [] });
    const net = { instances: [inst(0), inst(1), inst(2), inst(0, "dut"), inst(3)] };
    assert.deepStrictEqual(instanceLabels(net, cells), ["mzi #1", "mzi #2", "mmi1x2", "dut", "a".repeat(30)]);
    assert.strictEqual(shortCellName("phase_shifter_heater_L100_W2"), "phase_shifter_heater");
    assert.strictEqual(shortCellName("straight_L10"), "straight_L10");
});

test("connectivity: a routing chain that runs out is an open edge", () => {
    const net = { ...NET, connections: [[-1, 0, 0, 0], [0, 1, 1, 0]], unconnected: [[1, 1], [2, 0], [2, 1], [2, 2], [-1, 1]] };
    assert.deepStrictEqual(describe(net, CELLS).edges, ["in -> (open) [straight_L10,bend_euler_R10]"]);
});

test("netlist: an MZI's placements connect where their ports meet", { skip: wasmSkip }, async () => {
    const Module = await loadModule();
    Module.FS.writeFile("/input.layout", fs.readFileSync(path.join(__dirname, "fixtures", "kfactory_ports.gds")));
    const { hierarchy } = Module.parseGdsToLayers("/input.layout", {});
    const mzi = hierarchy.cells.find((c) => c.name.startsWith("mzi_"));
    const net = parseNetlist(mzi.netlist);
    assert.ok(net, "the MZI has no netlist");
    assert.strictEqual(net.truncated, false);
    assert.deepStrictEqual(describe(net, hierarchy.cells), {
        edges: [
            "o1 -> cp1.o1 []",
            "o2 -> cp2.o1 []",
            "cp1.o2 -> cp2.o2 [b1,sytl,b2,sxt,b3,sytr,b4]",
            "cp1.o3 -> cp2.o3 [b5,syl,b6,sxb,b7,sybr,b8]"
        ],
        unconnected: []
    });
    // A cell with no ported placements carries none, and neither does the
    // file's metadata cell.
    assert.ok(hierarchy.cells.filter((c) => c.netlist).every((c) => !c.name.startsWith("$$$")));
});

const browserSkip = !defaultVariant || !chromium ? "no built payload, or playwright's chromium is missing" : false;

test("the Connections panel lists the top cell's connections", { skip: browserSkip }, async () => {
    const bytes = fs.readFileSync(path.join(__dirname, "fixtures", "kfactory_ports.gds"));
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=ports.gds`);
        await page.waitForFunction(() => document.querySelector("gds-lens")?.shadowRoot
            ?.getElementById("loadingOverlay")?.classList.contains("hidden"), { timeout: 60_000 });
        const rows = await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            const title = [...root.querySelectorAll(".lil-title")]
                .find((t) => /^Connections/.test(t.textContent));
            const folder = title && title.closest(".lil-gui");
            if (!folder) return null;
            return { title: folder.querySelector(".lil-title").textContent,
                     rows: [...folder.querySelectorAll(".lil-controller .lil-name")].map((n) => n.textContent) };
        });
        assert.ok(rows, "no Connections folder");
        assert.strictEqual(rows.title, "Connections (3)");
        // The schematic's button, then the three connections.
        assert.strictEqual(rows.rows.length, 4);
        assert.strictEqual(rows.rows[0], "Show schematic");
        assert.match(rows.rows[3], /^bend_o1 ↔ bend_o2$/);
        // A row outlines and frames what it runs through.
        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            [...root.querySelectorAll(".lil-controller")]
                .find((r) => r.querySelector(".lil-name")?.textContent === "bend_o1 ↔ bend_o2")
                .querySelector("button").click();
        });
        assert.deepEqual(pageErrors, [], "the page threw");
    }, { "ports.gds": { type: "application/octet-stream", body: bytes } });
});

test("schematic: a box per component and pin, none overlapping, a line per connection", () => {
    // Everything at one point, so the boxes have to be pushed apart.
    const crowded = { ...NET, instances: NET.instances.map((inst) => ({ ...inst, box: [0, 0, 1, 1] })) };
    const { nodes, edges } = layoutSchematic(crowded, CELLS);
    assert.deepStrictEqual(nodes.map((n) => `${n.kind}:${n.label}`), ["component:splitter", "pin:in", "pin:out"]);
    for (let a = 0; a < nodes.length; a++) {
        for (let b = a + 1; b < nodes.length; b++) {
            assert.ok(!overlaps(nodes[a], nodes[b]), `${nodes[a].label} overlaps ${nodes[b].label}`);
        }
    }
    assert.strictEqual(edges.length, 2);
    assert.deepStrictEqual(edges[0].via, ["straight_L10", "bend_euler_R10"]);
    // Every line is right-angled.
    for (const { points } of edges) {
        for (let k = 1; k < points.length; k++) {
            assert.ok(points[k][0] === points[k - 1][0] || points[k][1] === points[k - 1][1]);
        }
    }
    // Two lines leaving the same box the same way do not share a run.
    const fan = {
        instances: [
            { cell: 2, name: "a", xform: [1, 0, 0, 1, 0, 0], box: [0, 0, 10, 10],
              ports: [pin("o1", 10, 2, 0), pin("o2", 10, 8, 0)] },
            { cell: 2, name: "b", xform: [1, 0, 0, 1, 0, 0], box: [100, 50, 110, 60],
              ports: [pin("o1", 100, 52, 180), pin("o2", 100, 58, 180)] }
        ],
        pins: [], connections: [[0, 0, 1, 0], [0, 1, 1, 1]], unconnected: []
    };
    const runs = layoutSchematic(fan, CELLS).edges.map(({ points }) => points[2][0]);
    assert.strictEqual(runs.length, 2);
    assert.ok(Math.abs(runs[0] - runs[1]) >= 6, `lanes too close: ${runs}`);
    assert.deepStrictEqual([sideOf(0), sideOf(90), sideOf(180), sideOf(270), sideOf(-90)],
        ["right", "top", "left", "bottom", "bottom"]);
});

test("the schematic draws the top cell and follows the canvas selection", { skip: browserSkip }, async () => {
    const bytes = fs.readFileSync(path.join(__dirname, "fixtures", "kfactory_ports.gds"));
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=ports.gds`);
        const idle = () => page.waitForFunction(() => document.querySelector("gds-lens")?.shadowRoot
            ?.getElementById("loadingOverlay")?.classList.contains("hidden"), { timeout: 60_000 });
        await idle();
        // The MZI as the top cell: two couplers and its two pins.
        const mzi = await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            [...root.querySelectorAll(".lil-controller")]
                .find((r) => r.querySelector(".lil-name")?.textContent === "Show schematic")
                .querySelector("button").click();
            return root.querySelector("#schematicSvg .sch-node:not(.sch-pin) > title").textContent;
        });
        assert.match(mzi, /^mzi \(mzi_/);
        await page.evaluate(() => document.querySelector("gds-lens").shadowRoot
            .querySelector("#schematicSvg .sch-node:not(.sch-pin)")
            .dispatchEvent(new MouseEvent("dblclick", { bubbles: true })));
        await page.waitForFunction(() => /^mzi_/.test(document.querySelector("gds-lens").shadowRoot
            .getElementById("schematicTitle").title), { timeout: 60_000 });
        assert.strictEqual(await page.evaluate(() => document.querySelector("gds-lens").shadowRoot
            .getElementById("schematicTitle").textContent), "mzi");
        await idle();
        const nodes = () => page.evaluate(() => [...document.querySelector("gds-lens").shadowRoot
            .querySelectorAll("#schematicSvg .sch-node")].map((g) =>
            `${g.querySelector("text").textContent}${g.classList.contains("sch-selected") ? "*" : ""}`));
        assert.deepStrictEqual(await nodes(), ["cp1", "cp2", "o1", "o2"]);
        assert.strictEqual(await page.evaluate(() => document.querySelector("gds-lens").shadowRoot
            .querySelectorAll("#schematicSvg .sch-edge").length), 4);

        // Selecting cp2's placement on the canvas marks its box. Its box is
        // the instance's, from the netlist; select at its middle at the Cell
        // level.
        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            [...root.querySelectorAll(".pick-row button")].find((b) => b.textContent === "Cell").click();
        });
        const center = await page.evaluate(async () => {
            const element = document.querySelector("gds-lens");
            const cells = (await element.getTopCells()).current;
            return cells;
        });
        assert.match(center, /^mzi_/);
        // cp2 sits at the right end of the MZI; its ports are o2 at x 81.1.
        const picked = await page.evaluate(async () => {
            const element = document.querySelector("gds-lens");
            for (let x = 60; x < 81; x += 0.5) {
                const info = await element.selectAt(x, 0);
                if (info && info.kind === "instance" && info.instanceName === "cp2") return info.instanceName;
            }
            return null;
        });
        assert.strictEqual(picked, "cp2");
        assert.deepStrictEqual(await nodes(), ["cp1", "cp2*", "o1", "o2"]);
        assert.deepEqual(pageErrors, [], "the page threw");
    }, { "ports.gds": { type: "application/octet-stream", body: bytes } });
});
