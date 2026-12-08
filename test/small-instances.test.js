// A copy of a repeated (instanced) cell drawn under 3 px on screen is drawn
// as one filled box instead of its own geometry (see kSmallInstancePx in
// renderer.cpp), and as its geometry again once it is larger.
//
// The cell is two small squares at opposite corners of a 3 x 3 µm box, so the
// middle of a copy is empty in its geometry and filled in its box.
// ?gdsInstanceThreshold=0 has this small fixture drawn instanced, and a huge
// gdsCacheMinPolygons keeps the layer cache out of it.
//
// Skipped for payloads that have not been built (npm run build).
import test from "node:test";
import assert from "node:assert";

import { chromium, defaultVariant, withPayload } from "./payload.js";
import { library, structure, box, aref } from "./inspect-fixture.js";

const skip = !defaultVariant || !chromium ? "no built payload, or playwright's chromium is missing" : false;

// 20 x 20 copies, 10 µm apart, from (0, 0).
const bytes = library([
    structure("DOTS", [box(1, 0, 0, 0, 0.2, 0.2), box(1, 0, 2.8, 2.8, 3, 3)]),
    structure("TOP", [aref("DOTS", 0, 0, 20, 20, 10, 10)])
], { name: "SMALL" });

const ROUTES = { "small.gds": { type: "application/octet-stream", body: bytes } };

// Whether the pixel at the middle of the copy at column 10, row 10 differs
// from the background, at `zoom` px/µm.
const middleDrawn = (page, zoom) => page.evaluate(async (z) => {
    const element = document.querySelector("gds-lens");
    const canvas = element.shadowRoot.getElementById("glCanvas");
    const gl = canvas.getContext("webgl2");
    // The copy's middle is (101.5, 101.5); the camera is centered on it.
    await element.setCamera({ panX: 101.5, panY: 101.5, zoom: z });
    const read = () => new Promise((resolve) => requestAnimationFrame(() => {
        const at = (x, y) => {
            const px = new Uint8Array(4);
            gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
            return Array.from(px);
        };
        const cx = Math.floor(canvas.width / 2), cy = Math.floor(canvas.height / 2);
        // The background: halfway to the next copy, where nothing is drawn.
        const gap = Math.round(5 * z);
        resolve({ middle: at(cx, cy), background: at(cx + gap, cy + gap) });
    }));
    let pixels = null;
    for (let i = 0; i < 3; i++) {
        await element.setCamera({ panX: 101.5, panY: 101.5, zoom: z });
        pixels = await read();
    }
    return pixels.middle.some((v, i) => Math.abs(v - pixels.background[i]) > 8);
}, zoom);

test("copies under 3 px are drawn as boxes, larger ones as their geometry", { skip }, async () => {
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=small.gds` +
                        "&gdsInstanceThreshold=0&gdsCacheMinPolygons=1e15");
        await page.waitForFunction(() => document.querySelector("gds-lens")?.shadowRoot
            ?.getElementById("loadingOverlay")?.classList.contains("hidden"), { timeout: 60_000 });

        // 3 µm at 0.8 px/µm is 2.4 px: a box, filled through the middle.
        assert.strictEqual(await middleDrawn(page, 0.8), true, "a small copy was not drawn as a box");
        // At 4 px/µm it is 12 px: the two corner squares, nothing between.
        assert.strictEqual(await middleDrawn(page, 4), false, "a large copy was drawn as a box");

        // Hiding the layer hides the boxes too.
        await page.evaluate(() => document.querySelector("gds-lens").setLayerVisible(1, 0, false));
        assert.strictEqual(await middleDrawn(page, 0.8), false, "a hidden layer's boxes were drawn");
        assert.deepEqual(pageErrors, [], "the page threw");
    }, ROUTES);
});
