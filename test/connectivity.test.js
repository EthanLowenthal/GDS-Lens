// Connectivity from the layout's ports: the per-cell matching the parse does
// (netlist.hpp, through the wasm), the folding of routing chains into single
// edges (connectivity.js), and the Connections panel in a browser.
import test from "node:test";
import assert from "node:assert";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { parseNetlist, instanceLabels, connectivityEdges, endLabel, shortCellName } from "../src/connectivity.js";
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
        assert.strictEqual(rows.rows.length, 3);
        assert.match(rows.rows[2], /^bend_o1 ↔ bend_o2$/);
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
