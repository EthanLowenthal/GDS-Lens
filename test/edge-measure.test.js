// Tests for Edges mode: a click near an edge of a shape picks that exact
// edge (from the inspect Worker's outlines, see edgeAt in viewer.js), two
// picked edges make a pair, and the pair reports the angle between the edges
// and the closest distance between them (see edge_geometry in renderer.cpp).
//
// sample_layout.gds: a 10x5um box on layer 1/0 with corners (0,0) and (10,5),
// and eight 2x1um boxes on layer 2/0 above it, among them one from (1,6) to
// (3,7).
//
// Skipped for payloads that have not been built (npm run build).
import test from "node:test";
import assert from "node:assert";

import { chromium, defaultVariant, withPayload } from "./payload.js";

const skip = !defaultVariant || !chromium
    ? "no built payload, or playwright's chromium is missing"
    : false;

const close = (actual, expected, what) =>
    assert.ok(Math.abs(actual - expected) < 1e-9, `${what}: ${actual}, expected ${expected}`);

// Opens sample_layout.gds in Edges mode and hands `fn` a click(point, nudge)
// that clicks `nudge` pixels off a world point, and edges(), the pairs.
async function withEdgesMode(fn) {
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=sample_layout.gds`);
        await page.waitForFunction(() => typeof window.gdsLens?.load === "function", { timeout: 30_000 });
        await page.waitForFunction(
            () => document.querySelector("gds-lens")?.shadowRoot
                ?.getElementById("loadingOverlay")?.classList.contains("hidden"),
            { timeout: 60_000 });

        const click = async ([wx, wy], [nx, ny]) => {
            const view = await page.evaluate(async () => {
                const element = document.querySelector("gds-lens");
                const canvas = element.shadowRoot.getElementById("glCanvas");
                const rect = canvas.getBoundingClientRect();
                return { ...await element.getCamera(), left: rect.left, top: rect.top,
                         width: canvas.width, height: canvas.height };
            });
            const x = view.left + view.width / 2 + (wx - view.panX) * view.zoom + nx;
            const y = view.top + view.height / 2 - (wy - view.panY) * view.zoom + ny;
            await page.mouse.move(x, y);
            await page.mouse.click(x, y);
        };
        const edges = () => page.evaluate(() => document.querySelector("gds-lens").getEdgeMeasurements());
        // Picking is asynchronous (a Worker query), so wait for the count.
        // Polled from here: waitForFunction takes an async predicate's
        // promise as an already-truthy answer.
        const waitForPairs = async (count) => {
            const deadline = Date.now() + 30_000;
            while ((await edges()).length !== count) {
                if (Date.now() > deadline) throw new Error(`timed out waiting for ${count} edge pairs`);
                await page.waitForTimeout(50);
            }
        };

        await page.evaluate(() => {
            const root = document.querySelector("gds-lens").shadowRoot;
            const button = [...root.querySelectorAll(".mode-row button")].find((b) => b.textContent === "Edges");
            button.click();
        });
        await fn({ page, click, edges, waitForPairs });
        assert.deepEqual(pageErrors, [], "the page threw");
    });
}

test("two edges meeting at a corner measure 90 degrees apart and 0 apart", { skip }, async () => {
    await withEdgesMode(async ({ click, edges, waitForPairs }) => {
        // The big box's bottom edge, then its left edge, each clicked a few
        // pixels off its middle.
        await click([5, 0], [0, 3]);
        await click([0, 2.5], [-3, 0]);
        await waitForPairs(1);
        const [pair] = await edges();
        const sorted = (e) => [[e.x0, e.y0], [e.x1, e.y1]].sort((p, q) => p[0] - q[0] || p[1] - q[1]);
        assert.deepStrictEqual(sorted(pair.a), [[0, 0], [10, 0]]);
        assert.deepStrictEqual(sorted(pair.b), [[0, 0], [0, 5]]);
        close(pair.angle, 90, "angle");
        close(pair.acuteAngle, 90, "acute angle");
        assert.strictEqual(pair.parallel, false);
        close(pair.distance, 0, "distance");
    });
});

test("parallel edges report the gap between them", { skip }, async () => {
    await withEdgesMode(async ({ click, edges, waitForPairs }) => {
        // The big box's top edge (y = 5) and the bottom edge of the box from
        // (1,6) to (3,7): 1um apart where they overlap.
        await click([2, 5], [0, -3]);
        await click([2, 6], [0, 3]);
        await waitForPairs(1);
        const [pair] = await edges();
        assert.strictEqual(pair.parallel, true);
        close(pair.angle, 0, "angle");
        close(pair.distance, 1, "distance");
    });
});

test("a click away from every edge picks nothing", { skip }, async () => {
    await withEdgesMode(async ({ click, edges, waitForPairs }) => {
        // The middle of the big box: 2.5um from its nearest edge, far over
        // the pick reach at any zoom that shows the layout.
        await click([5, 2.5], [0, 0]);
        await click([5, 0], [0, 3]);
        await click([10, 2.5], [3, 0]);
        // Had the first click picked an edge, the second would have finished
        // a pair with it, and the pair would not be the bottom and right edges.
        await waitForPairs(1);
        const [pair] = await edges();
        assert.deepStrictEqual([pair.a.y0, pair.a.y1], [0, 0], "edge a is the bottom edge");
        assert.deepStrictEqual([pair.b.x0, pair.b.x1], [10, 10], "edge b is the right edge");
        close(pair.angle, 90, "angle");
    });
});

test("added pairs report the angle the arc shows and the closest points", { skip }, async () => {
    await withEdgesMode(async ({ page, edges }) => {
        await page.evaluate(async () => {
            const element = document.querySelector("gds-lens");
            // A 30-degree taper opening to the right from (0,0): the arc's
            // angle is 30, the lines' acute angle too.
            await element.addEdgeMeasurement({ x0: 1, y0: 0, x1: 5, y1: 0 },
                { x0: 1 * Math.cos(Math.PI / 6), y0: 1 * Math.sin(Math.PI / 6),
                  x1: 5 * Math.cos(Math.PI / 6), y1: 5 * Math.sin(Math.PI / 6) });
            // Same lines, but the second edge on the other side of where they
            // meet: the opening between the edges is now 150 degrees.
            await element.addEdgeMeasurement({ x0: 1, y0: 0, x1: 5, y1: 0 },
                { x0: -1 * Math.cos(Math.PI / 6), y0: -1 * Math.sin(Math.PI / 6),
                  x1: -5 * Math.cos(Math.PI / 6), y1: -5 * Math.sin(Math.PI / 6) });
        });
        const [taper, opposite] = await edges();
        close(taper.angle, 30, "taper angle");
        close(taper.acuteAngle, 30, "taper acute angle");
        // Closest pair: the two edges' near ends, (1,0) on a and
        // (cos 30, sin 30) on b, since b's near end projects off a's start.
        close(taper.distance, Math.hypot(1 - Math.cos(Math.PI / 6), Math.sin(Math.PI / 6)), "taper distance");
        close(taper.closest.x0, 1, "closest point on a, x");
        close(taper.closest.y0, 0, "closest point on a, y");
        close(taper.closest.x1, Math.cos(Math.PI / 6), "closest point on b, x");
        close(taper.closest.y1, Math.sin(Math.PI / 6), "closest point on b, y");
        close(opposite.angle, 150, "opposite angle");
        close(opposite.acuteAngle, 30, "opposite acute angle");
        // From (1,0) on edge a to b's near end at (-cos 30, -sin 30).
        close(opposite.distance, Math.hypot(1 + Math.cos(Math.PI / 6), Math.sin(Math.PI / 6)), "opposite distance");
    });
});

test("Escape cancels a half-picked pair, then clears the finished ones", { skip }, async () => {
    await withEdgesMode(async ({ page, click, edges, waitForPairs }) => {
        await click([5, 0], [0, 3]);
        await click([0, 2.5], [-3, 0]);
        await waitForPairs(1);
        await click([2, 5], [0, -3]);
        // Lets the third click's pick land before Escape.
        await page.waitForFunction(() => document.querySelector("gds-lens").shadowRoot
            .querySelectorAll("#measureLabels .measure-label").length === 2, null, { timeout: 30_000 });
        await page.keyboard.press("Escape");
        assert.strictEqual((await edges()).length, 1, "the first Escape drops only the half-picked edge");
        await page.keyboard.press("Escape");
        assert.strictEqual((await edges()).length, 0, "the second clears the pairs");
    });
});
