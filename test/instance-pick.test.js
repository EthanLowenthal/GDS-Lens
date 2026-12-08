// Picking placements rather than shapes: each path step's box from the
// inspect index, and in a real browser the Select row (Shape | Cell | Auto),
// Alt+click one level up, one target per placement while stepping, and the
// card's path selecting a level.
//
// Skipped when the wasm bundle or the payload hasn't been built.
import test from "node:test";
import assert from "node:assert";

import { loadModule, skip as wasmSkip } from "./wasm-build.js";
import { packTag } from "../src/parse-split.js";
import { chromium, defaultVariant, withPayload } from "./payload.js";
import { library, structure, box, sref, aref } from "./inspect-fixture.js";

// LEAF: two boxes on top of each other, 2 x 1 µm at its origin.
// MID: LEAF at (0, 0), named "arm_a", and at (5, 0), named "arm_b".
// TOP: MID at (100, 0), named "mid_x"; MID turned 90 degrees at (0, 100),
// unnamed; LEAF as a 3 x 2 array at (200, 0), 10 µm apart; and a box of its
// own at (300, 0).
const bytes = library([
    structure("LEAF", [box(1, 0, 0, 0, 2, 1), box(4, 0, 0, 0, 2, 1)]),
    structure("MID", [
        sref("LEAF", 0, 0, { props: [[0, "arm_a"]] }),
        sref("LEAF", 5, 0, { props: [[0, "arm_b"]] })
    ]),
    structure("TOP", [
        sref("MID", 100, 0, { props: [[0, "mid_x"]] }),
        sref("MID", 0, 100, { angle: 90 }),
        aref("LEAF", 200, 0, 3, 2, 10, 10),
        box(2, 0, 300, 0, 304, 4)
    ])
], { name: "PICK" });

const RANKS = [[1, 0], [2, 0], [4, 0]].flatMap(([l, d], rank) => [packTag(l, d), rank]);

test("inspect: each path step carries its placement's box in world µm", { skip: wasmSkip }, async () => {
    const Module = await loadModule();
    Module.FS.writeFile("/input.layout", bytes);
    assert.ok(Module.inspectLoad("/input.layout", { releaseFile: true }).ok);
    const boxes = (x, y) => Module.inspectAt(x, y, 0.001, RANKS, 8, 0).hits[0].path
        .map((step) => [step.cell, Array.from(step.box, (v) => Number(v.toFixed(9)) || 0)]);

    // The turned MID: its subtree, 0..7 x 0..1, turned 90 degrees and moved.
    assert.deepStrictEqual(boxes(-0.5, 106), [
        ["TOP", [-1, 0, 304, 107]],
        ["MID", [-1, 100, 0, 107]],
        ["LEAF", [-1, 105, 0, 107]]
    ]);
    // One copy of the array: column 1, row 1.
    assert.deepStrictEqual(boxes(211, 10.5), [
        ["TOP", [-1, 0, 304, 107]],
        ["LEAF", [210, 10, 212, 11]]
    ]);
});

const browserSkip = !defaultVariant || !chromium ? "no built payload, or playwright's chromium is missing" : false;
const ROUTES = { "pick.gds": { type: "application/octet-stream", body: bytes } };

async function withViewer(fn) {
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=pick.gds`);
        await page.waitForFunction(() => typeof window.gdsLens?.load === "function", { timeout: 30_000 });
        await page.waitForFunction(() => document.querySelector("gds-lens")?.shadowRoot
            ?.getElementById("loadingOverlay")?.classList.contains("hidden"), { timeout: 60_000 });
        await fn(page);
        assert.deepEqual(pageErrors, [], "the page threw");
    }, ROUTES);
}

const setLevel = (page, label) => page.evaluate((wanted) => {
    const root = document.querySelector("gds-lens").shadowRoot;
    [...root.querySelectorAll(".pick-row button")].find((b) => b.textContent === wanted).click();
}, label);

// The selection's kind, cell, level, name, box and count, or null.
const pick = (page, x, y, index = 0) => page.evaluate(async ([px, py, i]) => {
    const info = await document.querySelector("gds-lens").selectAt(px, py, i);
    return info && { kind: info.kind, cell: info.cell, level: info.level ?? null,
                     name: info.instanceName ?? null, bbox: info.bbox, count: info.count,
                     path: info.pathText };
}, [x, y, index]);

const selected = (page) => page.evaluate(async () => {
    const info = await document.querySelector("gds-lens").getSelection();
    return info && { kind: info.kind, cell: info.cell, level: info.level ?? null, path: info.pathText };
});

// The page coordinates of a world point, through the viewer's own camera.
const toPage = (page, x, y) => page.evaluate(async ([wx, wy]) => {
    const element = document.querySelector("gds-lens");
    const camera = await element.getCamera();
    const rect = element.shadowRoot.getElementById("glCanvas").getBoundingClientRect();
    return [rect.left + rect.width / 2 + (wx - camera.panX) * camera.zoom,
            rect.top + rect.height / 2 - (wy - camera.panY) * camera.zoom];
}, [x, y]);

test("Select levels: Shape, Cell and Auto, one target per placement", { skip: browserSkip }, async () => {
    await withViewer(async (page) => {
        // Shape: both of LEAF's boxes are there to step through.
        const shape = await pick(page, 106, 0.5);
        assert.strictEqual(shape.kind, "polygon");
        assert.strictEqual(shape.count, 2);

        // Cell: the placement in the top cell, once for both boxes.
        await setLevel(page, "Cell");
        assert.deepStrictEqual(await pick(page, 106, 0.5), {
            kind: "instance", cell: "MID", level: 1, name: "mid_x",
            bbox: { minX: 100, minY: 0, maxX: 107, maxY: 1 }, count: 1, path: "TOP > MID #1"
        });
        // One copy of an array, not the whole array.
        const copy = await pick(page, 211, 10.5);
        assert.deepStrictEqual([copy.cell, copy.bbox], ["LEAF", { minX: 210, minY: 10, maxX: 212, maxY: 11 }]);
        // The top cell's own shape has no placement: it is picked as itself.
        assert.strictEqual((await pick(page, 302, 2)).kind, "polygon");

        // Auto: the outermost named placement. Under the named MID that is
        // the MID; under the unnamed one it is the named LEAF inside it.
        await setLevel(page, "Auto");
        assert.deepStrictEqual([(await pick(page, 106, 0.5)).name, (await pick(page, 106, 0.5)).level],
            ["mid_x", 1]);
        const inner = await pick(page, -0.5, 106);
        assert.deepStrictEqual([inner.cell, inner.level, inner.name], ["LEAF", 2, "arm_b"]);
        // Nothing named at all: the same as Cell.
        assert.deepStrictEqual([(await pick(page, 211, 10.5)).level], [1]);
    });
});

test("Alt+click goes up a level, and the card's path picks one", { skip: browserSkip }, async () => {
    await withViewer(async (page) => {
        await page.evaluate(() => document.querySelector("gds-lens").setCamera({ panX: 103.5, panY: 0.5, zoom: 60 }));
        const [px, py] = await toPage(page, 106, 0.5);

        // Shape level, Alt+click: the shape's own placement.
        await page.keyboard.down("Alt");
        await page.mouse.click(px, py);
        await page.waitForFunction(() => document.querySelector("gds-lens").shadowRoot
            .getElementById("inspectTitle").textContent === "arm_b");
        assert.deepStrictEqual(await selected(page),
            { kind: "instance", cell: "LEAF", level: 2, path: "TOP > MID #1 > LEAF #2" });
        // Again on the same spot: one more level up.
        await page.mouse.click(px, py);
        await page.waitForFunction(() => document.querySelector("gds-lens").shadowRoot
            .getElementById("inspectTitle").textContent === "mid_x");
        await page.keyboard.up("Alt");
        assert.deepStrictEqual(await selected(page), { kind: "instance", cell: "MID", level: 1, path: "TOP > MID #1" });

        // A plain click selects the shape; its opened path selects the
        // placement in the top cell.
        await page.evaluate(() => document.querySelector("gds-lens").clearSelection());
        await pick(page, 106, 0.5);
        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            root.querySelector("#inspectTable button.path-toggle").click();
            [...root.querySelectorAll("#inspectTable button.path-step")]
                .find((b) => b.textContent === "MID #1").click();
        });
        assert.deepStrictEqual(await selected(page), { kind: "instance", cell: "MID", level: 1, path: "TOP > MID #1" });
        const card = await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            const rows = {};
            for (const tr of root.querySelectorAll("#inspectTable tr")) {
                rows[tr.querySelector("th").textContent] = tr.querySelector("td").textContent;
            }
            return { title: root.getElementById("inspectTitle").textContent, size: rows.Size };
        });
        assert.deepStrictEqual(card, { title: "mid_x", size: "7 × 1 µm" });

        // Hovering at the Cell level outlines without throwing.
        await setLevel(page, "Cell");
        await page.mouse.move(px, py);
        await page.mouse.move(px + 3, py);
    });
});

test("Shift+click selects several, and takes one back out", { skip: browserSkip }, async () => {
    await withViewer(async (page) => {
        await page.evaluate(() => document.querySelector("gds-lens").setCamera({ panX: 150, panY: 50, zoom: 2 }));
        await setLevel(page, "Cell");
        const shiftClick = async (x, y) => {
            const [px, py] = await toPage(page, x, y);
            await page.keyboard.down("Shift");
            await page.mouse.click(px, py);
            await page.keyboard.up("Shift");
        };
        const selections = () => page.evaluate(async () =>
            (await document.querySelector("gds-lens").getSelections()).map((s) => s.pathText));
        await shiftClick(106, 0.5);
        await page.waitForFunction(() => document.querySelector("gds-lens").shadowRoot
            .getElementById("inspectTitle").textContent === "mid_x");
        await shiftClick(211, 10.5);
        await page.waitForFunction(() => /2 selected/.test(document.querySelector("gds-lens").shadowRoot
            .getElementById("inspectStatus").textContent));
        assert.deepStrictEqual(await selections(), ["TOP > MID #1", "TOP > LEAF [1,1]"]);
        // The first one again: out of the selection.
        await shiftClick(106, 0.5);
        await page.waitForFunction(() => !/selected/.test(document.querySelector("gds-lens").shadowRoot
            .getElementById("inspectStatus").textContent));
        assert.deepStrictEqual(await selections(), ["TOP > LEAF [1,1]"]);
        // A plain click starts over.
        await pick(page, 106, 0.5);
        assert.deepStrictEqual(await selections(), ["TOP > MID #1"]);
    });
});

test("Spotlight dims what is outside the selection; the hierarchy follows it", { skip: browserSkip }, async () => {
    await withViewer(async (page) => {
        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            [...root.querySelectorAll(".fill-row button")].find((b) => b.textContent === "Solid").click();
        });
        // The pixel at a world point, read the way fill-patterns.test.js does.
        const pixel = (x, y) => page.evaluate(async ([wx, wy]) => {
            const element = document.querySelector("gds-lens");
            const canvas = element.shadowRoot.getElementById("glCanvas");
            const gl = canvas.getContext("webgl2");
            const camera = { panX: 150, panY: 50, zoom: 2 };
            let out = null;
            for (let i = 0; i < 3; i++) {
                await element.setCamera(camera);
                out = await new Promise((resolve) => requestAnimationFrame(() => {
                    const px = new Uint8Array(4);
                    const sx = Math.round(canvas.width / 2 + (wx - camera.panX) * camera.zoom);
                    const sy = Math.round(canvas.height / 2 + (wy - camera.panY) * camera.zoom);
                    gl.readPixels(sx, sy, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
                    resolve(Array.from(px));
                }));
            }
            return out;
        }, [x, y]);
        const background = await pixel(250, 80);
        const distance = (a, b) => a.slice(0, 3).reduce((sum, v, i) => sum + Math.abs(v - b[i]), 0);
        // The top cell's own box, and the selected placement's shape.
        const outsideBefore = await pixel(302, 2);
        const insideBefore = await pixel(106, 0.5);

        await setLevel(page, "Cell");
        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            [...root.querySelectorAll(".lil-controller")]
                .find((r) => r.querySelector(".lil-name")?.textContent === "Spotlight")
                .querySelector("input").click();
        });
        await pick(page, 106, 0.5);
        const outsideAfter = await pixel(302, 2);
        const insideAfter = await pixel(106, 0.5);
        assert.ok(distance(outsideAfter, background) < distance(outsideBefore, background) / 2,
            `outside: ${outsideBefore} -> ${outsideAfter}, background ${background}`);
        assert.deepStrictEqual(insideAfter, insideBefore, "the selection itself was dimmed");

        // With the panel open, selecting a placement opens the tree to it.
        await page.evaluate(() => document.querySelector("gds-lens").shadowRoot
            .getElementById("hierarchyShowBtn").click());
        await pick(page, 211, 10.5);
        const row = await page.evaluate(() => document.querySelector("gds-lens").shadowRoot
            .querySelector("#hierarchyTree .hier-selected .hier-name")?.textContent ?? null);
        assert.strictEqual(row, "LEAF");
    });
});
