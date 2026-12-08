// Tests for the fill patterns: which pattern each layer gets (from the
// automatic cycle, or from a .lyp's dither-pattern), and that the pattern is
// drawn on the same pixels whether or not the frame went through the layer
// cache (see kFragmentShaderSrc's u_patternPhase in shaders.hpp).
//
// Skipped for payloads that have not been built (npm run build).
import test from "node:test";
import assert from "node:assert";

import { chromium, defaultVariant, withPayload } from "./payload.js";

const skip = !defaultVariant || !chromium
    ? "no built payload, or playwright's chromium is missing"
    : false;

async function withViewer(query, fn) {
    await withPayload(defaultVariant, async (page, port) => {
        const pageErrors = [];
        page.on("pageerror", (err) => pageErrors.push(String(err).split("\n")[0]));
        await page.goto(`http://127.0.0.1:${port}/gds-lens.html?src=sample_layout.gds${query}`);
        await page.waitForFunction(() => typeof window.gdsLens?.load === "function", { timeout: 30_000 });
        await page.waitForFunction(
            () => document.querySelector("gds-lens")?.shadowRoot
                ?.getElementById("loadingOverlay")?.classList.contains("hidden"),
            { timeout: 60_000 });
        await fn(page);
        assert.deepEqual(pageErrors, [], "the page threw");
    });
}

const patterns = (page) => page.evaluate(async () => {
    const layers = await document.querySelector("gds-lens").getLayers();
    return Object.fromEntries(layers.map((l) => [`${l.layer}/${l.datatype}`, l.pattern]));
});

const lyp = (entries, extra = "") => `<?xml version="1.0" encoding="utf-8"?>
<layer-properties>
${entries.map(([source, pattern]) => ` <properties>
  <frame-color>#ff0000</frame-color>
  <fill-color>#ff8080</fill-color>
  ${pattern ? `<dither-pattern>${pattern}</dither-pattern>` : ""}
  <source>${source}@1</source>
 </properties>`).join("\n")}
${extra}
</layer-properties>`;

const CUSTOM = ` <custom-dither-pattern>
  <pattern>
   <line>*...</line>
   <line>.*..</line>
  </pattern>
  <order>1</order>
  <name>my pattern</name>
 </custom-dither-pattern>`;

test("layers get patterns from the cycle, or the ones a .lyp names", { skip }, async () => {
    await withViewer("", async (page) => {
        const auto = await patterns(page);
        assert.ok(Object.values(auto).every((p) => /^I\d+$/.test(p)), JSON.stringify(auto));
        assert.notStrictEqual(auto["1/0"], auto["2/0"], "consecutive layers share a pattern");

        // A built-in pattern by number; an entry with none keeps its own.
        await page.evaluate((text) => document.querySelector("gds-lens").setLyp("a.lyp", text),
            lyp([["1/0", "I3"], ["2/0", ""]]));
        let got = await patterns(page);
        assert.strictEqual(got["1/0"], "I3");
        assert.strictEqual(got["2/0"], auto["2/0"]);

        // The file's own pattern ("C0" is <order> 1), and a reference to one
        // the file does not define, a number past the built-in set and
        // something that is not a pattern name, which all fall back to the
        // cycle.
        await page.evaluate((text) => document.querySelector("gds-lens").setLyp("b.lyp", text),
            lyp([["1/0", "C0"], ["2/0", "C7"]], CUSTOM));
        got = await patterns(page);
        assert.strictEqual(got["1/0"], "C0");
        assert.strictEqual(got["2/0"], auto["2/0"]);

        await page.evaluate((text) => document.querySelector("gds-lens").setLyp("c.lyp", text),
            lyp([["1/0", "I99"], ["2/0", "stripes"]]));
        got = await patterns(page);
        assert.strictEqual(got["1/0"], auto["1/0"]);
        assert.strictEqual(got["2/0"], auto["2/0"]);
    });
});

// The pixels the fill adds to the frame, settled at the home camera, in
// Pattern and in Solid. The layer cache normally waits for millions of
// polygons; ?gdsCacheMinPolygons=0 turns it on for this small layout and a
// huge value keeps it off, so two runs differ in nothing else.
async function fillPixels(cacheMin) {
    let result = null;
    await withViewer(`&gdsCacheMinPolygons=${cacheMin}`, async (page) => {
        result = await page.evaluate(async () => {
            const element = document.querySelector("gds-lens");
            const canvas = element.shadowRoot.getElementById("glCanvas");
            const gl = canvas.getContext("webgl2");
            const home = await element.getCamera();
            // No preserveDrawingBuffer: set the camera to queue the renderer's
            // own frame, then read inside a requestAnimationFrame registered
            // after it (as in frame-cache.test.js), a few times over so the
            // cache's settle timer has fired and the cache was rendered here.
            const read = () => new Promise((resolve) => requestAnimationFrame(() => {
                const pixels = new Uint8Array(canvas.width * canvas.height * 4);
                gl.readPixels(0, 0, canvas.width, canvas.height, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
                resolve(pixels);
            }));
            const settled = async () => {
                let pixels = null;
                for (let i = 0; i < 4; i++) {
                    await element.setCamera(home);
                    await new Promise((resolve) => setTimeout(resolve, 150));
                    await element.setCamera(home);
                    pixels = await read();
                }
                return pixels;
            };
            const fill = (label) => {
                const row = [...element.shadowRoot.querySelectorAll(".lil-controller")]
                    .find((r) => r.querySelector(".lil-name")?.textContent === "Fill");
                [...row.querySelectorAll("button")].find((b) => b.textContent === label).click();
            };
            const changed = (a, b) => {
                const out = [];
                for (let i = 0; i < a.length; i += 4) {
                    if (a[i] !== b[i] || a[i + 1] !== b[i + 1] || a[i + 2] !== b[i + 2]) out.push(i / 4);
                }
                return out;
            };
            fill("None");
            const outline = await settled();
            fill("Hatch");
            const pattern = await settled();
            fill("Solid");
            const solid = await settled();
            return { pattern: changed(outline, pattern), solid: changed(outline, solid) };
        });
    });
    return result;
}

test("the fill pattern lands on the same pixels with the layer cache on as off", { skip }, async () => {
    const direct = await fillPixels(1e15);
    const cached = await fillPixels(0);

    assert.ok(direct.pattern.length > 0, "Pattern drew no fill");
    // A pattern leaves gaps; a solid fill covers the polygons' insides.
    assert.ok(direct.solid.length > direct.pattern.length,
        `Solid changed ${direct.solid.length} pixels, Pattern ${direct.pattern.length}`);
    // Compared inside the polygons only. On their edges the fill shows
    // through the outline at a tenth of its strength, and the cache's 8-bit
    // premultiplied copy can round that difference away, so an edge pixel can
    // count as filled in one run and not the other wherever the pattern is.
    const cachedSolid = new Set(cached.solid);
    const inside = new Set(direct.solid.filter((i) => cachedSolid.has(i)));
    const within = (pixels) => pixels.filter((i) => inside.has(i));
    const want = within(direct.pattern), got = within(cached.pattern);
    assert.ok(want.length > 0.9 * direct.pattern.length, "too little of the pattern was inside the polygons");
    assert.deepStrictEqual(got, want, "the pattern moved through the cache");
});
