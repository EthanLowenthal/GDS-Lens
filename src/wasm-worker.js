import { describeLoadFailure } from "./load-errors.js";

// Runs the parse/flatten/triangulate half of loading a layout file (GDSII or
// OASIS) off the main thread. Either way createGdstkModule is already in
// scope by the time this file's own code runs, but how it got there depends
// on the host (see createParseWorker in viewer.js):
//
// On an ordinary page the worker is a small blob that importScripts() both
// gds-lens-engine.js and this file by absolute URL, and the wasm binary is a
// separate file the module fetches for itself.
//
// Some hosts can do neither. A VS Code webview is the worked example: its
// resource protocol serves `<script src>` tags in the main document fine, but
// a Worker (even a blob one) can't reach it at all -- importScripts against
// that URL fails with a NetworkError before it even gets to CSP, and fetch()
// fails the same way even from the main thread, so the binary can't be
// fetched either. Such a host uses the inline-wasm build (-sSINGLE_FILE=1,
// binary embedded in the .js), concatenates its full text with this file's,
// and returns a Worker built from the result through the ViewerHost's
// createWorker() hook -- no network involved. See createWorker in
// hosts/browser.js for the ordinary case this replaces.
//
// createGdstkModule() instantiates the *same* wasm module used on the main
// thread. Its main() calls init_gl(), which fails harmlessly here (no
// "#glCanvas" -- no DOM at all, same as running under plain Node for
// headless testing) and returns before touching any DOM/GL state, so this
// stays a pure computation module in this context: renderer.cpp's
// parseGdsToLayers() does the parse/flatten/triangulate work and posts
// 'gdsProgress' messages directly (see report_progress() in renderer.cpp).
//
// createGdstkModule() returns a Promise -- a rejection there (or any other
// async failure below) would otherwise vanish as an unhandled rejection
// inside this Worker instead of reaching viewer.js's worker.onerror (that
// only fires for *synchronous* throws), leaving the main thread waiting
// forever with no error and no progress. Every path below explicitly
// posts a 'gdsResult' failure instead of letting anything fail silently.
// Relay console.log/error to the main thread as 'gdsLog' messages -- this
// worker has no DOM of its own, so viewer.js's on-screen #debugPanel is the
// only way these are visible without a DevTools window correctly attached to
// this specific webview (which has proven fiddly to get right). Args are
// stringified defensively since not everything passed to console.log here
// (e.g. Error objects, the Module object) is guaranteed structured-cloneable.
//
// The relay is unconditional; the *real* console is not. A worker's console
// output lands in the embedding page's DevTools, and a dozen breadcrumbs per
// load is noise in an application that merely has a viewer on it. So log lines
// reach the console only when the main thread asked for tracing (the `debug`
// flag on the parse message -- the element's `debug` attribute or ?gdsDebug=1,
// see debugRequested in viewer.js). Errors always go through: a failed load is
// worth a console line whoever is looking.
let debugToConsole = false;
// One-shot guard on the progress tagging below: a worker only ever handles one
// parse, but wrapping self.postMessage twice would still be a bug worth not
// having.
let taggingProgress = false;
function safeStringify(arg) {
    if (typeof arg === "string") return arg;
    if (arg instanceof Error) return arg.stack || arg.message;
    try {
        return JSON.stringify(arg);
    } catch {
        return String(arg);
    }
}
const originalLog = console.log.bind(console);
const originalError = console.error.bind(console);
console.log = (...args) => {
    if (debugToConsole) originalLog(...args);
    try {
        postMessage({type: "gdsLog", level: "log", text: args.map(safeStringify).join(" ")});
    } catch {
        // ignore -- best-effort relay only
    }
};
console.error = (...args) => {
    originalError(...args);
    try {
        postMessage({type: "gdsLog", level: "error", text: args.map(safeStringify).join(" ")});
    } catch {
        // ignore -- best-effort relay only
    }
};

console.log("[GDS worker] script started executing, typeof createGdstkModule:", typeof createGdstkModule);

self.onerror = (msg, url, line, col, err) => {
    console.error("[GDS worker] self.onerror:", msg, "at", url + ":" + line + ":" + col, err && err.stack);
};
self.addEventListener("unhandledrejection", (event) => {
    console.error("[GDS worker] unhandled promise rejection inside worker:", event.reason);
});

// Where to fetch gds-lens-engine.wasm from, for the build that keeps it separate.
// Emscripten would resolve it against this worker's own script URL, which is
// a blob: with no directory to speak of, so viewer.js passes the real one in.
// Absent (the inline-wasm build, or a host that assembles the worker itself)
// there is no binary to locate and the default is left alone.
function moduleArgs() {
    const base = self.gdsLensScriptBase;
    if (!base) return {};
    return { locateFile: (file) => new URL(file, base).href };
}

// Click to inspect (see inspect.hpp in the engine), in two Workers of this
// same script. The first reads the file and hands the index it built back as
// flat arrays ('inspect' -> 'inspectSnapshot'), and is terminated: reading
// takes far more memory than the index, and a wasm heap never gives memory
// back. The second takes the arrays ('inspectRestore' -> 'inspectReady') and
// stays up answering 'inspectAt', holding the index and nothing else, until
// the viewer terminates it because the layout it describes was replaced.
let inspectModule = null;

const SNAPSHOT_ARRAYS = ["roots", "counts", "xy", "starts", "tagIndex", "tags", "placements", "labels", "text",
    "reps", "boxes"];

function startInspect(message) {
    debugToConsole = !!message.debug;
    createGdstkModule(moduleArgs()).then((Module) => {
        Module.FS.writeFile("/input.layout", new Uint8Array(message.fileData));
        const options = { releaseFile: true, snapshot: true };
        if (message.root) options.root = message.root;
        const result = Module.inspectLoad("/input.layout", options);
        console.log("[GDS worker] inspect index:", result.ok ? `${result.polygons} polygons, ` +
                    `${result.placements} placements, ${result.labels} labels` : result.error);
        const transferList = result.ok ? SNAPSHOT_ARRAYS.map((name) => result.snapshot[name].buffer) : [];
        postMessage({ type: "inspectSnapshot", ...result }, transferList);
    }).catch((err) => {
        console.error("[GDS worker] inspect index failed:", err, err && err.stack);
        postMessage({ type: "inspectSnapshot", ok: false, error: describeLoadFailure(err, "Inspect worker failed") });
    });
}

function restoreInspect(message) {
    debugToConsole = !!message.debug;
    createGdstkModule(moduleArgs()).then((Module) => {
        Module.inspectRestore(message.snapshot);
        inspectModule = Module;
        postMessage({ type: "inspectReady", ok: true });
    }).catch((err) => {
        console.error("[GDS worker] inspect restore failed:", err, err && err.stack);
        postMessage({ type: "inspectReady", ok: false, error: describeLoadFailure(err, "Inspect worker failed") });
    });
}

function answerInspect(message) {
    if (!inspectModule) {
        postMessage({ type: "inspectHits", id: message.id, hits: [], total: 0, truncated: false });
        return;
    }
    const result = inspectModule.inspectAt(message.x, message.y, message.tolerance, message.ranks, message.limit,
                                           message.labelPx || 0);
    const transferList = result.hits.map((hit) => hit.points.buffer);
    postMessage({ type: "inspectHits", id: message.id, hits: result.hits, total: result.total,
                  truncated: result.truncated }, transferList);
}

console.log("[GDS worker] registering onmessage handler");
self.onmessage = (event) => {
    const message = event.data;
    console.log("[GDS worker] received message, type:", message.type);
    if (message.type === "inspect") return startInspect(message);
    if (message.type === "inspectRestore") return restoreInspect(message);
    if (message.type === "inspectAt") return answerInspect(message);
    if (message.type !== "parse") return;
    debugToConsole = !!message.debug;
    // report_progress() in renderer.cpp posts 'gdsProgress' straight from
    // inside the parse, with no idea it is one shard of several; the main
    // thread needs to know which worker each one came from to add them up.
    // Tagging them on the way out keeps that knowledge out of the C++.
    if (message.shard && !taggingProgress) {
        taggingProgress = true;
        // Bound and replaced on `self` rather than as a bare global: this file
        // is an ES module in the bundled build (so a bare `postMessage(...)`
        // call would have no `this`), and EM_ASM's own unqualified call
        // resolves through the global object either way.
        const realPostMessage = self.postMessage.bind(self);
        const shardIndex = message.shard.index;
        self.postMessage = (data, transfer) => {
            if (data && data.type === "gdsProgress") data = {...data, shard: shardIndex};
            return transfer === undefined ? realPostMessage(data) : realPostMessage(data, transfer);
        };
    }

    console.log("[GDS worker] fileData byteLength:", message.fileData && message.fileData.byteLength);
    console.log("[GDS worker] calling createGdstkModule()...");
    createGdstkModule(moduleArgs()).then((Module) => {
        console.log("[GDS worker] createGdstkModule() resolved, Module keys:", Object.keys(Module).filter(k => typeof Module[k] === "function"));
        // Extension-less name on purpose: GDSII vs OASIS is decided by the
        // file's own header inside the wasm (gds_common::detect_format), so
        // nothing here has to know or plumb through which one this is.
        console.log("[GDS worker] writing /input.layout to MEMFS...");
        Module.FS.writeFile("/input.layout", new Uint8Array(message.fileData));
        // On a split parse (see parse-split.js) this worker is one shard of
        // several: `tags` are the layers it alone is responsible for, and only
        // the first shard collects the parts of the result that describe the
        // whole design rather than a slice of it -- the cell hierarchy, the
        // ports, and the labels, none of which are filtered by layer and would
        // otherwise come back once per shard. An unsplit load passes no
        // options and gets the lot, as before.
        //
        // `root` is the cell to draw as the top (the Top cell control, or the
        // hierarchy's "Open as top"), the same for every shard; absent, every
        // top cell is drawn.
        const shard = message.shard || null;
        const options = shard
            ? {tags: shard.tags, stripes: shard.stripes, labels: shard.index === 0,
               hierarchy: shard.index === 0, releaseFile: true}
            : {};
        if (message.root) options.root = message.root;
        // A test's override of when a repeated cell is drawn instanced (see
        // gdsInstanceThreshold in viewer.js).
        if (typeof message.instanceThreshold === "number") Module.setInstanceThreshold(message.instanceThreshold);
        console.log("[GDS worker] calling Module.parseGdsToLayers('/input.layout')",
                    shard
                        ? `shard ${shard.index} of ${shard.count}, ${shard.tags.length} tags` +
                          ` (${(shard.stripes || []).length / 3} shared)`
                        : "unsplit");
        const result = Module.parseGdsToLayers("/input.layout", options);
        console.log("[GDS worker] parseGdsToLayers returned, ok:", result.ok, "format:", result.format, "error:", result.error);
        // releaseFile already dropped it; unlinking twice would throw.
        if (!options.releaseFile) Module.FS.unlink("/input.layout");

        if (!result.ok) {
            postMessage({type: "gdsResult", ok: false, error: result.error});
            return;
        }

        console.log("[GDS worker] layers:", result.layers.length, "instance groups:", result.instanceGroups.length,
                    "cells:", result.hierarchy ? result.hierarchy.cellCount : 0, "-- posting gdsResult back to main thread");
        const transferList = [];
        for (const layer of result.layers) {
            transferList.push(layer.vertices.buffer, layer.outlineIndices.buffer, layer.fillIndices.buffer);
            // Label text (see attach_labels in renderer.cpp). Only the
            // top-level layer entries carry it -- an instanced cell's labels
            // are expanded into world space during the flatten, so the
            // per-group entries below have no text of their own.
            transferList.push(layer.textChars.buffer, layer.textLengths.buffer,
                              layer.textOrigins.buffer, layer.textAnchors.buffer);
        }
        for (const group of result.instanceGroups) {
            transferList.push(group.instances.buffer);
            for (const layer of group.layers) {
                transferList.push(layer.vertices.buffer, layer.outlineIndices.buffer, layer.fillIndices.buffer);
            }
        }
        // hierarchy (see build_hierarchy in renderer.cpp) is plain objects and
        // numbers -- one entry per cell in the file -- except for each row's
        // per-placement transforms, which are Float64Arrays and so worth
        // transferring rather than cloning. They're capped library-wide
        // (kMaxHierarchyPlacements), so this walk is bounded and most rows
        // (single placements) carry none at all.
        for (const cell of (result.hierarchy && result.hierarchy.cells) || []) {
            for (const ref of cell.refs) {
                if (ref.placements) transferList.push(ref.placements.buffer);
            }
        }
        // The kfactory ports expanded to world space (see collect_world_ports
        // in renderer.cpp): flat typed arrays, one per field, so a layout with
        // many thousands of them is a handful of buffers rather than objects.
        const ports = result.ports && result.ports.xydw ? result.ports : null;
        if (ports) {
            transferList.push(ports.xydw.buffer, ports.type.buffer, ports.nameChars.buffer,
                              ports.nameOffsets.buffer);
        }
        postMessage(
            {type: "gdsResult", ok: true, shard: shard ? shard.index : 0,
             layers: result.layers, instanceGroups: result.instanceGroups,
             hierarchy: result.hierarchy && result.hierarchy.cells ? result.hierarchy : null,
             bbox: result.bbox, hasGeometry: result.hasGeometry, ports,
             topCells: result.topCells, root: result.root},
            transferList
        );
        console.log("[GDS worker] postMessage(gdsResult) call returned");
    }).catch((err) => {
        console.error("[GDS worker] createGdstkModule() chain rejected:", err, err && err.stack);
        postMessage({type: "gdsResult", ok: false, error: describeLoadFailure(err, "Layout worker failed")});
    });
};
console.log("[GDS worker] onmessage handler registered, script finished top-level execution");
