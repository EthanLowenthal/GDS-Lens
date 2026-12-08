import { rankCellMatches, cellPathToTarget } from "./cell-search.js";
import { parseMarkerFile, flattenMarkerModel } from "./marker-parsers.js";
import { describeLoadFailure, describeDecodeFailure } from "./load-errors.js";
import { decodeLayoutBytes, looksGzipped } from "./layout-bytes.js";
import { propertyRows, oneLine } from "./property-format.js";
import { scanGdsTags, planShards, shardCount, mergeShardResults, packTag } from "./parse-split.js";
import { parseNetlist, instanceLabels, connectivityEdges, endLabel, shortCellName } from "./connectivity.js";
import { layoutSchematic, portColor } from "./schematic.js";
// Resolved by the build to engine-source.js (the served payloads) or
// engine-source.esm.js (the bundled module). A bare specifier because
// esbuild's alias only rewrites those, not relative paths.
import { loadGdstkFactory, workerBundle } from "gds-lens:engine";
// Inlined at build time (esbuild's text loader), because a component has to
// carry its own markup and styles: there is no separate document for a host
// page to load them from.
import shellHtml from "./viewer-shell.html";
import viewerCss from "./viewer.css";
// lil-gui as a real dependency rather than a vendored UMD file: it publishes
// an ES module and, importantly here, its stylesheet as a plain .css file. The
// panel lives in our shadow root, which cannot see the stylesheet lil-gui
// would otherwise append to document.head, so we inject it ourselves.
//
// "lil-gui-css" is an alias the build resolves to that file (see
// build-webview.mjs). It needs one because lil-gui's exports map declares only
// import/require, so the stylesheet ships in the package but has no subpath
// that can reach it.
import GUI from "lil-gui";
import guiCss from "lil-gui-css";

// Thin bootstrap: instantiate the wasm module and relay what the host hands in
// into it. JS never touches GDS/GL data -- that all lives in
// wasm/renderer.cpp (gdstk GDSII/OASIS parsing, GL context, shaders, camera
// and input), which attaches to #glCanvas and the shadow root itself. The
// control surface (load .lyp button + per-layer visibility toggles) is built
// with lil-gui, a real dependency (see the import above).
//
// Loading a layout file is split across a Worker (see wasm-worker.js, shipped
// as gds-lens-worker.js) and this
// main-thread module: the Worker instantiates its own copy of the same wasm
// module and runs parseGdsToLayers() (parse + flatten + triangulate, no
// GL/DOM) so the canvas/lil-gui panel stay responsive on very large files,
// reporting progress via 'gdsProgress' messages along the way. Once it posts
// back the flattened geometry, this thread's Module.uploadLayers() does the
// (fast, GPU-bound) VBO upload -- the only part that needs the GL context.


// ---- Shared across every viewer on the page ----
// Each <gds-lens> gets its own viewer, its own wasm instance and its own GL
// context (see createViewer below). These three things are the exception:
// they are properties of the *page*, so there is exactly one of each no matter
// how many viewers are live.

// Every viewer currently mounted, in creation order. Only the global error
// hooks below use it, to report a page-level failure into whichever debug
// panels are open.
const liveViewers = new Set();

// Which viewer the keyboard belongs to. The shortcuts ([, ], m, h, /, Escape)
// are bound on window rather than on the element, because focus is usually
// inside the lil-gui panel rather than on the canvas -- so with two viewers
// live, both would act on every keystroke. The most recently pointed-at
// viewer wins; with only one on the page that is always the one, which is why
// this changes nothing for the single-viewer case.
let activeViewer = null;

// Installed once, on the first viewer, and never removed: these report
// failures that are not attributable to any one viewer.
let globalHooksInstalled = false;
function installGlobalHooks() {
    if (globalHooksInstalled) return;
    globalHooksInstalled = true;
    // addEventListener rather than assigning window.onerror, which would
    // clobber the embedding page's own handler -- a component has no business
    // taking that over, and with more than one viewer the last to mount would
    // win it anyway.
    window.addEventListener("error", (event) => {
        reportGlobalFailure(
            "[GDS] window error:", event.message, "at",
            event.filename + ":" + event.lineno + ":" + event.colno,
            event.error && event.error.stack
        );
    });
    window.addEventListener("unhandledrejection", (event) => {
        reportGlobalFailure("[GDS] unhandled promise rejection on main thread:", event.reason);
    });
}

// Fans a page-level failure out to every live debug panel. Logged to the
// console once rather than once per viewer.
function reportGlobalFailure(...args) {
    console.error(...args);
    for (const viewerFail of liveViewers) {
        try {
            viewerFail(...args);
        } catch {
            // A panel that cannot render its own error is not worth a second
            // error. The console above already has it.
        }
    }
}

// Puts `text` on the clipboard. Resolves when it got there, rejects when it
// did not.
//
// navigator.clipboard alone fails on several embedding pages: a cross-origin
// iframe without allow="clipboard-write", a page served over plain http (where
// navigator.clipboard is undefined), and a document that does not have focus.
// document.execCommand("copy") is not subject to those checks, only to the
// click that triggered it, so it is tried whenever the async API is missing or
// refuses.
function copyText(text) {
    const legacyCopy = () => {
        // Outside the viewer's shadow root: a selection inside a shadow tree is
        // not what execCommand copies in every browser.
        const area = document.createElement("textarea");
        area.value = text;
        area.setAttribute("readonly", "");
        area.style.cssText = "position:fixed;top:0;left:0;width:1px;height:1px;opacity:0;";
        const previousFocus = document.activeElement;
        document.body.appendChild(area);
        area.select();
        let ok;
        try {
            ok = document.execCommand("copy");
        } catch {
            ok = false;
        }
        area.remove();
        if (previousFocus && typeof previousFocus.focus === "function") {
            previousFocus.focus({ preventScroll: true });
        }
        return ok;
    };
    if (!navigator.clipboard || typeof navigator.clipboard.writeText !== "function") {
        return legacyCopy() ? Promise.resolve() : Promise.reject(new Error("clipboard unavailable"));
    }
    return navigator.clipboard.writeText(text).catch((err) => {
        if (legacyCopy()) return;
        throw err;
    });
}

// ---- Layout properties ----
// The engine hands property lists over as JSON (see property_json.hpp);
// property-format.js turns a list into the rows the viewer shows.

function parsePropertyJson(text) {
    if (!text) return null;
    try {
        const list = JSON.parse(text);
        return Array.isArray(list) && list.length > 0 ? list : null;
    } catch {
        return null;
    }
}

// Builds a viewer in `mountTarget`, and returns the surface a host drives it
// through. Called once per <gds-lens> that connects (see gds-lens.js).
//
// This is a factory rather than a module body because a page may hold more
// than one viewer: everything below -- the shadow tree, the lil-gui panel, the
// wasm instance and its GL context -- is per-viewer state, and a module body
// runs once. Each wasm instance carries its own copy of renderer.cpp's
// file-scope globals (its GL program, VAO, camera and layer table) in its own
// linear memory, which is what makes two live viewers independent rather than
// two things fighting over one renderer.
export function createViewer(mountTarget) {
    // The viewer lives in a shadow root so it can be dropped into a page that has
    // its own styles: nothing here escapes, and nothing outside reaches in.
    //
    // The element is handed over by <gds-lens>'s connectedCallback (gds-lens.js),
    // which is what defers all of this until one connects. Passing it in rather
    // than querying for it is also what keeps this correct when the <gds-lens>
    // is itself inside someone else's shadow root, where document.querySelector
    // would not find it. The fallbacks are for calling createViewer() bare,
    // which only a test or a page driving the module directly does.
    let hostElement = mountTarget || document.querySelector("gds-lens") ||
        document.body.appendChild(document.createElement("gds-lens"));
    let shadow = hostElement.shadowRoot || hostElement.attachShadow({ mode: "open" });
    shadow.innerHTML = `<style>${guiCss}</style><style>${viewerCss}</style>${shellHtml}`;

    // Every lookup is scoped to the shadow root. ShadowRoot is a DocumentFragment,
    // which implements NonElementParentNode, so getElementById works on it exactly
    // as on a document.
    let viewerRoot = shadow;

    // The element carrying the viewer's state classes (theme-light, debug,
    // hierarchy-open, ...), which viewer.css selects on. The host element rather
    // than the shadow root, because a DocumentFragment is not an element and
    // cannot carry classes -- and because :host() then lets a page theme the
    // viewer from outside.
    let rootEl = hostElement;

    // Resolved in one pass at startup rather than one lookup per element. All of
    // these are static in viewer-shell.html (nothing below creates an element with
    // an id), and the shell is injected into the shadow root just above, so the
    // tree is fully built by the time this runs. A missing element yields
    // undefined rather than null, which the falsy guards throughout this file
    // already handle: a host still holding stale HTML from before a panel existed
    // must not throw and abort the rest of setup.
    const els = Object.fromEntries(
        Array.from(viewerRoot.querySelectorAll("[id]"), (el) => [el.id, el])
    );

    // On-screen debug log (see #debugPanel in viewer-shell.html): the viewer's own
    // trace output, plus 'gdsLog' messages relayed from the Worker (which has no
    // DOM of its own to render into), so debugging doesn't depend on getting the
    // right DevTools window attached to the right frame -- the log is just
    // selectable text in the page itself.
    //
    // This used to be done by assigning window.console.log/error. It cannot be:
    // this is a component in someone else's page, and replacing a global the host
    // owns means the host's own logging appends to our panel for the life of the
    // page (growing a detached <div> forever once the element is removed), with no
    // way to opt out. Everything here routes through trace()/fail() instead, and
    // the host's console is left exactly as we found it.
    const debugLogEl = els.debugLog;

    // A long-lived page can log a lot. The panel is a debugging aid, not a
    // transcript, so old lines are dropped rather than retained forever.
    const MAX_DEBUG_LINES = 500;

    function safeStringify(arg) {
        if (typeof arg === "string") return arg;
        if (arg instanceof Error) return arg.stack || arg.message;
        try {
            return JSON.stringify(arg);
        } catch {
            return String(arg);
        }
    }
    function appendDebugLine(text, isError) {
        if (!debugLogEl) return;
        const line = document.createElement("div");
        if (isError) line.className = "err";
        line.textContent = `[${new Date().toISOString().slice(11, 23)}] ${text}`;
        debugLogEl.appendChild(line);
        while (debugLogEl.childElementCount > MAX_DEBUG_LINES) {
            debugLogEl.removeChild(debugLogEl.firstElementChild);
        }
        debugLogEl.scrollTop = debugLogEl.scrollHeight;
    }

    // Opt-in, because the breadcrumbs below are useful when a load misbehaves and
    // noise on every successful one. `debug` on the element covers an embedder
    // driving the component; ?gdsDebug=1 covers a plain page where the markup
    // isn't the reader's to edit.
    const debugRequested = () => {
        if (rootEl && rootEl.hasAttribute && rootEl.hasAttribute("debug")) return true;
        try {
            return new URLSearchParams(location.search).get("gdsDebug") === "1";
        } catch {
            return false;
        }
    };
    const traceToConsole = debugRequested();

    // Overrides how many Workers a parse is split across (see parse-split.js),
    // which is otherwise decided from the file's size and the machine's core
    // count. `shards` on the element for an embedder, ?gdsShards=N for a plain
    // page. 1 turns splitting off, which is the setting worth reaching for if
    // a layout loads wrongly and the split parse is the suspect; the tests use
    // it in the other direction, to split a fixture far too small to trigger
    // it on its own. Anything unparseable or out of range is ignored.
    const shardsRequested = () => {
        let raw = null;
        if (rootEl && rootEl.getAttribute) raw = rootEl.getAttribute("shards");
        if (raw === null) {
            try {
                raw = new URLSearchParams(location.search).get("gdsShards");
            } catch {
                raw = null;
            }
        }
        const count = Number(raw);
        return Number.isInteger(count) && count >= 1 && count <= 16 ? count : null;
    };
    const shardOverride = shardsRequested();

    // Overrides the polygon count above which pan and zoom reproject a cached
    // render instead of drawing the geometry (see kCacheMinPolygons in
    // renderer.cpp). ?gdsCacheMinPolygons=0 turns the cache on for any layout,
    // which is how a test checks the cache path on a fixture small enough to
    // reason about; a huge value turns it off. URL only: it is a diagnostic,
    // not something an embedder should need to tune.
    const cacheMinRequested = () => {
        let raw;
        try {
            raw = new URLSearchParams(location.search).get("gdsCacheMinPolygons");
        } catch {
            return null;
        }
        if (raw === null || raw === "") return null;
        const count = Number(raw);
        return Number.isFinite(count) && count >= 0 ? count : null;
    };
    const cacheMinOverride = cacheMinRequested();
    // The same for the polygon count above which a repeated cell is drawn
    // instanced (see kInstanceThreshold in renderer.cpp): 0 instances every
    // cell placed often enough, so a test can reach the instanced paths, and
    // the small-copy boxes, with a small fixture.
    const instanceThresholdOverride = (() => {
        let raw;
        try {
            raw = new URLSearchParams(location.search).get("gdsInstanceThreshold");
        } catch {
            return null;
        }
        if (raw === null || raw === "") return null;
        const count = Number(raw);
        return Number.isFinite(count) && count >= 0 ? count : null;
    })();

    // Breadcrumbs: the panel always, the host's console only when asked.
    function trace(...args) {
        appendDebugLine(args.map(safeStringify).join(" "), false);
        if (traceToConsole) console.log(...args);
    }

    // Failures: the panel and the console, always. These are the lines that
    // explain a blank viewer, so they are never gated behind a flag.
    function fail(...args) {
        appendDebugLine(args.map(safeStringify).join(" "), true);
        console.error(...args);
    }
    // Null-guarded: a missing element here (e.g. a webview still holding stale
    // HTML from before this panel existed) must not throw and abort the rest of
    // this script -- everything below, including the window "message" listener
    // that shows the loading bar at all, depends on this file finishing setup.
    const debugPanelEl = els.debugPanel;
    const debugToggleBtn = els.debugToggleBtn;
    if (debugToggleBtn && debugPanelEl) {
        debugToggleBtn.addEventListener("click", () => {
            const open = debugPanelEl.classList.toggle("hidden") === false;
            debugToggleBtn.setAttribute("aria-expanded", String(open));
        });
    }
    const debugCopyBtn = els.debugCopyBtn;
    if (debugCopyBtn) {
        debugCopyBtn.addEventListener("click", () => {
            const text = debugLogEl ? debugLogEl.innerText : "";
            copyText(text).then(
                () => trace("[GDS] debug log copied to clipboard"),
                (err) => {
                    // Clipboard API can be blocked in a sandboxed webview -- fall back
                    // to selecting the text so the user can Cmd/Ctrl+C manually.
                    fail("[GDS] clipboard write failed, select-all instead:", err);
                    if (!debugLogEl) return;
                    const range = document.createRange();
                    range.selectNodeContents(debugLogEl);
                    const sel = window.getSelection();
                    sel.removeAllRanges();
                    sel.addRange(range);
                }
            );
        });
    }

    trace("[GDS] viewer.js starting to execute");

    // Page-level failures (see installGlobalHooks) are reported into this
    // viewer's panel for as long as it is live. Registered here rather than at
    // the end of setup because the breadcrumbs below are exactly what one
    // wants if setup itself throws.
    liveViewers.add(fail);
    installGlobalHooks();

    // The keyboard follows the pointer. Capture phase and the host element
    // rather than the shadow root, so this still fires for a click on the
    // lil-gui panel; and pointerdown rather than focus, because a drag on the
    // canvas never moves focus at all.
    // Every listener this viewer puts on `window` or on its element carries
    // this signal, and dispose() aborts it. Listeners are the one thing that
    // would otherwise outlive destroy(): a handler on window holds its closure,
    // the closure holds this whole scope, and the scope holds the wasm
    // instance -- so a destroyed viewer stayed resident (and its keydown
    // handler kept running) for the life of the page.
    const disposeController = new AbortController();
    const disposeSignal = disposeController.signal;

    // ---- The outcome of a load ----
    // loadLayout() hands work to a worker and returns; the result arrives as a
    // message some time later. So that load() can nonetheless be awaited for
    // what actually happened, the promise it returns is settled from here:
    // resolved when the geometry is on screen (see startWorker), rejected from
    // showFatalError, which every failure path already funnels through. One
    // load in flight at a time -- a newer one supersedes the older, which is
    // told so with an AbortError, the same name fetch() uses for the same
    // thing, so a caller can tell "you were replaced" from "this file is bad".
    // ---- Comparison slots ----
    // A viewer holds up to two layouts at once, drawn through one camera into
    // one canvas: slot "a" is the ordinary single-file case, slot "b" is the
    // second layout a comparison loads alongside it. Everything that is per
    // *layout* rather than per viewer lives in these two records -- the load
    // in flight, its generation, the promise load() returned, the filename.
    //
    // Everything else (the camera, the layer panel, the rulers, the mode) is
    // deliberately NOT per slot. There is one of each, so there is nothing to
    // keep in step between the two layouts: they cannot disagree about where
    // the view is because there is only one view. That is the entire reason
    // this is one viewer with two documents rather than two viewers.
    const SLOT_IDS = ["a", "b"];
    const slotOf = (id) => (id === "b" ? slots[1] : slots[0]);
    const slots = SLOT_IDS.map((id, index) => ({
        id,
        index,
        // The load in flight for this slot, so a reload can cancel it: the
        // Workers parsing it, and the results they have posted back so far.
        // Per slot rather than shared: a comparison loads both layouts at
        // once, and a single "active worker" would have the second load
        // terminate the first one's parse.
        //
        // More than one Worker because a large layout's parse is split across
        // several, each reading a slice of the layers (see parse-split.js);
        // an unsplit load is just the one-element case of the same thing.
        workers: [],
        // Per-shard parse results and progress, held until every shard has
        // reported so they can be merged into one upload and one progress bar.
        shardResults: null,
        shardProgress: null,
        generation: 0,
        pending: null,
        // View state captured for this slot's in-flight reload, re-applied
        // once its geometry is uploaded. Null on a first open.
        viewState: null,
        // Set by a top-cell switch: frame the new top once it is uploaded,
        // where a reload keeps the camera.
        reframe: false,
        name: null,
        hierarchy: null,
        // The bytes this slot was loaded from, kept so the top cell can be
        // changed without asking the host for the file again (see setTopCell).
        // Held as given, so a gzipped file stays compressed here.
        source: null,
        // The cell asked to be drawn as the top, or null for every top cell
        // (the default). Carried across a reload; reset by loading another file.
        topCell: null,
        // What the last parse reported: the file's own top cells, and the
        // cell it actually drew as the top (null when it drew all of them).
        topCells: [],
        root: null,
        loaded: false,
        // The click-to-inspect worker for what this slot drew, started on the
        // first click (see inspectorFor) and dropped when that changes.
        inspector: null
    }));

    function abortError(message) {
        const err = new Error(message);
        err.name = "AbortError";
        return err;
    }

    // Settles one slot's load promise, or every outstanding one when no slot
    // is named -- which is what a fatal error or a destroyed viewer is: not
    // one layout failing, but the viewer no longer drawing anything.
    function settleLoad(kind, value, slot = null) {
        for (const candidate of slot ? [slot] : slots) {
            const pending = candidate.pending;
            if (!pending) continue;
            candidate.pending = null;
            pending[kind](value);
        }
    }

    const anyLoadInFlight = () => slots.some((slot) => slot.workers.length > 0);

    // Set once it is known that nothing will ever be drawn: no WebGL2 context
    // could be made, or the one there was has been lost. A load after that
    // fails fast with the reason instead of parsing a file into a void.
    let glUnavailable = false;
    const GL_UNAVAILABLE =
        "WebGL2 is not available: this browser does not support it, has it " +
        "disabled, or the page has reached its limit on live WebGL contexts. " +
        "GDS Lens needs a WebGL2 context to draw.";
    const GL_LOST =
        "The graphics context was lost — the GPU was reset or the browser " +
        "reclaimed it. Reload the page to continue.";

    if (!activeViewer) activeViewer = hostElement;
    hostElement.addEventListener("pointerdown", () => { activeViewer = hostElement; },
                                 { capture: true, signal: disposeSignal });
    const hasKeyboard = () => activeViewer === hostElement;

    // Detaches what would otherwise outlive the viewer, and gives the GL
    // context back (destroyRenderer in renderer.cpp) rather than waiting for
    // the canvas to be collected -- which is the point for a page that is
    // calling destroy() because it hit the per-page context cap. The wasm
    // heap itself is not freed by any Emscripten call; dropping the last
    // reference to this viewer is what lets the browser collect it, and the
    // abort above is what makes that reference actually the last.
    // Watches the canvas's own box so the renderer can resize its drawing
    // buffer to match (see watchCanvasSize). Null until the module is live,
    // since there is nothing to tell before then.
    let canvasResizeObserver = null;

    function dispose() {
        liveViewers.delete(fail);
        lightMediaQuery.removeEventListener("change", applyTheme);
        themeObserver.disconnect();
        canvasResizeObserver?.disconnect();
        disposeController.abort();
        if (activeViewer === hostElement) activeViewer = null;
        for (const slot of slots) {
            stopWorkers(slot);
            dropInspector(slot);
        }
        settleLoad("reject", abortError("the viewer was destroyed"));
        // Through the promise rather than resolvedModule: a viewer destroyed
        // while its module is still instantiating must still let go of the
        // context that instantiation is about to create.
        modulePromise.then((Module) => {
            if (typeof Module.destroyRenderer === "function") Module.destroyRenderer();
            // destroyRenderer drops Emscripten's side of the context; this is
            // what hands the browser its slot back. WEBGL_lose_context is the
            // one sanctioned way to release a context on purpose, and it is
            // why the listeners were aborted first: the `webglcontextlost`
            // this fires is not an error on a viewer that asked for it.
            if (!glUnavailable && glCanvas && typeof glCanvas.getContext === "function") {
                glCanvas.getContext("webgl2")?.getExtension("WEBGL_lose_context")?.loseContext();
            }
        }).catch(() => {
            // Never came up, so there is nothing to give back.
        });
        trace("[GDS] viewer disposed");
    }

    // Everything this file needs from whatever is embedding it. hosts/browser.js
    // installs a default implementation for a plain page; an embedder replaces it
    // by setting window.gdsLensHost before this script runs. Nothing below knows
    // which host it has -- see hosts/browser.js for the interface.
    const host = (typeof window !== "undefined" && window.gdsLensHost) || {};
    // A host that never arrived is the one failure that looks like nothing at all:
    // with no connect() there is nobody to hand a layout in, so the viewer sits
    // on its idle "No layout loaded" forever with an empty log. Nearly always a gds-lens-host.js
    // that did
    // not load (a 404, or a CSP that blocked it), so say that plainly rather than
    // leaving the bar to be interpreted.
    if (!window.gdsLensHost) {
        fail(
            "[GDS] no window.gdsLensHost -- gds-lens-host.js did not load or did not " +
            "run. " +
            "Nothing can drive the viewer, so no layout will ever appear."
        );
    }
    // Every method is optional, so calls go through these rather than being
    // guarded one by one at each site. A missing service is not an error: it means
    // the embedder does not offer it, and the control for it is hidden.
    const hostCan = (name) => typeof host[name] === "function";
    const hostCall = (name, ...args) => (hostCan(name) ? host[name](...args) : undefined);

    // Where a keystroke is typing rather than a command: a textarea, an
    // editable element, or an input other than the ones that only take a
    // click. Shared by the keydown handler and the keyboard context a host
    // is told about, so the two agree on what "typing" is.
    const NON_TEXT_INPUTS = new Set(["checkbox", "radio", "button", "submit", "reset", "range", "color", "file", "image"]);
    const isTextEntry = (el) => !!el && (
        el.tagName === "TEXTAREA"
        || (el.tagName === "INPUT" && !NON_TEXT_INPUTS.has(el.type))
        || el.isContentEditable === true);
    trace("[GDS] host ready; Worker:", typeof Worker, "Blob:", typeof Blob, "bundled worker:", !!workerBundle);

    // container: the panel belongs inside the shadow root, not at document level.
    // injectStyles: false: lil-gui otherwise appends its stylesheet to
    // document.head, which a shadow root does not see, so the panel would render
    // unstyled. Its CSS is carried in viewer.css instead (see the lil-gui block
    // there), alongside everything else the shadow root owns.
    const gui = new GUI({ width: 260, container: viewerRoot.getElementById("guiHost"), injectStyles: false });

    // A touch-only device: coarse pointer *and* no hover, so a touchscreen
    // laptop (coarse pointer, but a mouse too) is not one. Two things follow
    // from it -- the panel starts collapsed, and distance mode is withheld --
    // and both are about the same thing: what a fingertip can do, and how much
    // room there is to do it in.
    const touchOnly = typeof window.matchMedia === "function"
        && window.matchMedia("(pointer: coarse) and (hover: none)").matches;
    const actions = {
        // Clicking the row always opens the file dialog (load, or replace the
        // current file); the injected ✕ (see setFileChip) handles unloading.
        loadLypFile: () => Promise.resolve(hostCall("pickLyp")).then((picked) => {
            if (picked) applyLyp(picked.name, picked.text);
        }),
        loadMarkerFile: () => Promise.resolve(hostCall("pickMarkers")).then((picked) => {
            if (picked) applyMarkers(picked.name, picked.text);
        }),
        resetView: () => modulePromise.then((Module) => Module.resetView()),
        showShortcuts: () => openShortcuts(),
        // The Fill row (see fillRow) is saved as these two: fill on or
        // off, and with it on, flat instead of patterned. Match g_show_infill
        // and g_solid_fill in renderer.cpp.
        showInfill: false,
        solidFill: false,
        fillMode: "none",
        showText: false,
        // Off by default, like the text: a photonics layout declares ports on
        // nearly every cell, and drawn at every placement they are arrows over
        // the geometry someone opening the file came to see. The Ports folder
        // lists the top cell's either way. Matches g_show_ports in renderer.cpp.
        showPorts: false,
        mergeOverlaps: false,
        // Dims everything outside what is selected. Viewer-side: the
        // renderer only draws the boxes it is handed (see updateSpotlight).
        spotlight: false,
        // On by default -- matches g_show_grid in renderer.cpp, which is the
        // renderer's own initial state (nothing pushes this value down at startup).
        showGrid: true
    };
    // ---- Display folder ----
    // Everything here is either set once and forgotten (the render toggles, the
    // .lyp) or reached for occasionally (a marker database, refitting the view) --
    // so it's one closed folder rather than eight rows above the layer list, which
    // is what the panel is actually for. Closed by default: nothing in here has to
    // be visible to read a layout.
    const displayFolder = gui.addFolder("Display");
    displayFolder.close();

    // What each render toggle means in wasm. One table rather than the call
    // inlined into each row's onChange, so the set of toggles reads as a set.
    const DISPLAY_SETTERS = {
        showInfill: (Module, on) => Module.setShowInfill(on),
        solidFill: (Module, on) => Module.setSolidFill(on),
        showText: (Module, on) => Module.setShowText(on),
        showPorts: (Module, on) => Module.setShowPorts(on),
        mergeOverlaps: (Module, on) => Module.setMergeMode(on),
        spotlight: () => updateSpotlight(),
        showGrid: (Module, on) => Module.setShowGrid(on)
    };

    // The toggles are remembered across layouts: the host's saveDisplay is
    // handed all of them whenever the user flips one, and loadDisplay hands
    // them back at mount (see the end of this block). Only the user's own
    // changes are saved. A toggle the viewer flips for itself, such as Text
    // turning on to show a label search's hit, or the stored values being put
    // back, goes through setDisplayQuietly and is not.
    let saveDisplayChanges = true;
    // Set by the first toggle the user flips, so stored values arriving after
    // it do not overwrite what they just chose.
    let displayTouched = false;

    function setDisplay(key, value) {
        actions[key] = value;
        if (saveDisplayChanges) {
            displayTouched = true;
            const prefs = {};
            for (const name of Object.keys(DISPLAY_SETTERS)) prefs[name] = actions[name];
            hostCall("saveDisplay", prefs, viewer);
        }
        return modulePromise.then((Module) => DISPLAY_SETTERS[key](Module, value));
    }

    // lil-gui's setValue runs onChange synchronously, so the flag covers it.
    function setDisplayQuietly(controller, value) {
        saveDisplayChanges = false;
        try {
            controller.setValue(value);
        } finally {
            saveDisplayChanges = true;
        }
    }

    // None draws only the polygons' outlines. Hatch fills each layer with its
    // own pattern (or the one its .lyp names), so stacked layers stay readable
    // through each other; Solid fills them flat and translucent. Saved as the
    // showInfill and solidFill booleans rather than as the mode, so a host
    // that stores only booleans keeps working.
    //
    // A row of buttons rather than a dropdown, so all three choices show and
    // one click picks: built by hand like the Mode row (see modeRow), since
    // lil-gui has no segmented-control type.
    const FILL_MODES = [
        { id: "none", label: "None", title: "Outlines only" },
        { id: "pattern", label: "Hatch", title: "Fill each layer with its own pattern" },
        { id: "solid", label: "Solid", title: "Fill each layer with a flat, translucent color" }
    ];
    const fillButtons = new Map();
    const fillRow = document.createElement("div");
    fillRow.className = "lil-controller mode-row fill-row";
    const fillName = document.createElement("div");
    fillName.className = "lil-name";
    fillName.textContent = "Fill";
    const fillWidget = document.createElement("div");
    fillWidget.className = "lil-widget mode-widget";
    fillWidget.setAttribute("role", "radiogroup");
    fillWidget.setAttribute("aria-label", "Fill");
    for (const mode of FILL_MODES) {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.textContent = mode.label;
        btn.title = mode.title;
        btn.dataset.fill = mode.id;
        btn.setAttribute("role", "radio");
        btn.addEventListener("click", () => setFillMode(mode.id));
        fillWidget.appendChild(btn);
        fillButtons.set(mode.id, btn);
    }
    fillRow.append(fillName, fillWidget);
    displayFolder.$children.prepend(fillRow);

    function showFillMode(id) {
        for (const [modeId, btn] of fillButtons) {
            btn.classList.toggle("mode-active", modeId === id);
            btn.setAttribute("aria-checked", String(modeId === id));
        }
    }

    function setFillMode(id) {
        if (id === actions.fillMode) return;
        actions.fillMode = id;
        showFillMode(id);
        actions.solidFill = id === "solid";
        modulePromise.then((Module) => Module.setSolidFill(actions.solidFill));
        return setDisplay("showInfill", id !== "none");
    }
    showFillMode(actions.fillMode);
    // Draw the layout's own labels (GDSII/OASIS TEXT elements) at a fixed
    // on-screen size, in each label's layer color -- off by default because a
    // full chip's worth of text buries the geometry it sits on.
    // A label is only selectable while it is drawn, so turning text off lets
    // go of a selected one.
    const textController = displayFolder.add(actions, "showText").name("Text")
        .onChange((show) => {
            if (!show && selection?.kind === "label") clearShapeSelection();
            return setDisplay("showText", show);
        });
    textController.domElement.title = "Show layout text labels, drawn in their layer's color";
    // The ports gdsfactory / kfactory wrote into the file (see kfactory_ports.hpp):
    // a bar across each port's width, an arrow the way it faces, and its name
    // once few enough are on screen to read.
    const portsController = displayFolder.add(actions, "showPorts").name("Ports")
        .onChange((show) => setDisplay("showPorts", show));
    portsController.domElement.title =
        "Show the ports the layout declares: a bar across each, an arrow the way it faces, " +
        "its name close in. The top cell's are drawn at every zoom, the placed cells' once zoomed in";
    // Draw each layer as the union of its polygons (boundary + fill only, no
    // internal edges) -- a pure render-mode toggle, no re-parse involved.
    const mergeController = displayFolder.add(actions, "mergeOverlaps").name("Merge Overlaps")
        .onChange((on) => setDisplay("mergeOverlaps", on));
    // Everything outside the selection is dimmed, so a placement or a shape
    // reads against the rest of the design without hiding it.
    const spotlightController = displayFolder.add(actions, "spotlight").name("Spotlight")
        .onChange((on) => setDisplay("spotlight", on));
    spotlightController.domElement.title = "Dim everything outside the selection";
    // Background reference grid, pitched at a power-of-ten nm/µm/mm step that
    // follows the zoom (see draw_grid).
    const gridController = displayFolder.add(actions, "showGrid").name("Grid")
        .onChange((show) => setDisplay("showGrid", show));
    gridController.domElement.title = "Show the background grid, spaced at a round step that follows the zoom";

    const displayControllers = {
        showText: textController,
        showPorts: portsController,
        mergeOverlaps: mergeController,
        spotlight: spotlightController,
        showGrid: gridController
    };

    // Puts back the toggles the host remembered. Anything that is not a
    // boolean for a known toggle is ignored, so stored state from an older or
    // newer version cannot break the panel.
    function applyStoredDisplay(prefs) {
        if (!prefs || typeof prefs !== "object" || displayTouched) return;
        if (typeof prefs.showInfill === "boolean") {
            const mode = !prefs.showInfill ? "none" : prefs.solidFill === true ? "solid" : "pattern";
            saveDisplayChanges = false;
            try {
                setFillMode(mode);
            } finally {
                saveDisplayChanges = true;
            }
        }
        for (const [key, controller] of Object.entries(displayControllers)) {
            if (typeof prefs[key] === "boolean" && prefs[key] !== actions[key]) {
                setDisplayQuietly(controller, prefs[key]);
            }
        }
    }

    // The two file loaders live under the toggles because that's the order they're
    // used in over a session: the render toggles are a preference, and a .lyp or a
    // marker database is loaded once (and then remembered across reopens by the
    // extension host, so most sessions never touch these rows at all).
    const lypController = displayFolder.add(actions, "loadLypFile").name("Load .lyp File");
    const markerController = displayFolder.add(actions, "loadMarkerFile").name("Load Marker File (.lyrdb / DRC)");
    displayFolder.add(actions, "resetView").name("Reset View");
    // Last, under Reset View: it changes nothing, so it sits with the row that
    // also only acts on the view, out of the way of the toggles.
    displayFolder.add(actions, "showShortcuts").name("Keyboard Shortcuts");

    // On a phone the panel is most of the screen, so it starts collapsed to its
    // title bar rather than opening over the layout: the point of arriving is
    // to see the design, and one tap on the bar brings the controls back. Left
    // open everywhere a pointer hovers, where it costs a corner of a much
    // larger window.
    if (touchOnly) gui.close();

    // ---- Interaction mode (Pan / Distance / Angle) ----
    // The canvas can only do one thing with a click, so the two are exclusive
    // modes rather than an "on top of panning" toggle: in Pan mode a drag moves
    // the view, in Distance mode clicks place the ruler's two ends (see
    // on_mousedown in renderer.cpp) and dragging does nothing. Rendered as a
    // segmented pair of buttons -- a checkbox would say "measure is an extra",
    // which is exactly the wrong mental model. Wasm only needs the boolean; the
    // row below is the whole difference.
    const MODES = [
        { id: "pan", label: "Pan", title: "Drag to pan the view, wheel to zoom, click a shape to inspect it" },
        {
            id: "measure",
            label: "Distance",
            title: "Click two points to measure between them. Snaps to nearby vertices and edges " +
                   "(Alt to place freely), Shift constrains to horizontal/vertical, Esc cancels."
        },
        {
            id: "edges",
            label: "Angle",
            title: "Click two edges of the layout's shapes to see the angle between them and the closest " +
                   "distance. Drag still pans. Esc cancels."
        }
    ];
    let currentMode = "pan";
    // The world point the latest Angle-mode hover asked about, or null; see
    // hoverEdge.
    let edgeHoverAt = null;
    const modeButtons = new Map();

    // Built by hand instead of via gui.add(): lil-gui has no segmented-control
    // type. Reusing its own .lil-controller/.lil-name/.lil-widget classes means
    // the row picks up the panel's row metrics and theme colors for free (the
    // button styling itself lives in viewer.css).
    const modeRow = document.createElement("div");
    modeRow.className = "lil-controller mode-row";
    const modeName = document.createElement("div");
    modeName.className = "lil-name";
    modeName.textContent = "Mode";
    const modeWidget = document.createElement("div");
    modeWidget.className = "lil-widget mode-widget";
    for (const mode of MODES) {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.textContent = mode.label;
        btn.title = mode.title;
        // Measuring is left to the compatibility mouse events a tap produces
        // (the canvas's touch handlers in renderer.cpp bow out while the mode
        // is on), and on a touch-only device that is a poor tool: with no
        // hover the snap indicator only appears after the tap that already
        // used it, and the point it snapped to is under a fingertip. Offered
        // greyed out rather than half-working.
        if (mode.id === "measure" && touchOnly) {
            btn.disabled = true;
            btn.title = "Measuring needs a pointer that hovers: use a mouse or a trackpad.";
        }
        btn.addEventListener("click", () => setMode(mode.id));
        modeWidget.appendChild(btn);
        modeButtons.set(mode.id, btn);
    }
    modeRow.appendChild(modeName);
    modeRow.appendChild(modeWidget);
    // First row in the panel, above the Display folder and the layer list: it's the
    // one control here that changes what a click on the canvas does, so it's the one
    // that has to be found without opening anything. prepend rather than append
    // because the folders and the layer list are added to $children by the load
    // path, which runs long after this.
    gui.$children.prepend(modeRow);

    function setMode(id) {
        // Also guards the M key, which calls straight in here.
        if (id === "measure" && touchOnly) return;
        if (currentMode === id) return;
        currentMode = id;
        if (id !== "pan") clearHoverBox();
        for (const [modeId, btn] of modeButtons) {
            btn.classList.toggle("mode-active", modeId === id);
        }
        // Leaving distance mode drops a half-placed ruler but keeps the finished
        // ones (see setMeasureMode in renderer.cpp) -- so the row below has to be
        // re-read either way.
        edgeHoverAt = null;
        modulePromise.then((Module) => {
            Module.setMeasureMode(id === "measure");
            Module.setEdgeMode(id === "edges");
            refreshRulerRow(Module);
        });
    }
    modeButtons.get(currentMode).classList.add("mode-active");

    // ---- Select level ----
    // What a plain click selects: the shape under the pointer, or the
    // placement it sits in. Cell is the placement in the drawn top cell; Auto
    // is the outermost placement the layout names (an instance name stored on
    // the reference, see instanceName), else the same as Cell. Alt+click goes
    // one level up from either, and the card's path picks any level.
    const PICK_LEVELS = [
        { id: "shape", label: "Shape", title: "A click selects the shape under the pointer" },
        { id: "cell", label: "Cell",
          title: "A click selects the placement in the top cell that holds the shape under the pointer" },
        { id: "auto", label: "Auto",
          title: "A click selects the outermost named instance that holds the shape under the pointer, " +
                 "or the placement in the top cell when nothing there is named" }
    ];
    let pickLevel = "shape";
    const pickButtons = new Map();
    const pickRow = document.createElement("div");
    pickRow.className = "lil-controller mode-row pick-row";
    const pickName = document.createElement("div");
    pickName.className = "lil-name";
    pickName.textContent = "Select";
    const pickWidget = document.createElement("div");
    pickWidget.className = "lil-widget mode-widget";
    pickWidget.setAttribute("role", "radiogroup");
    pickWidget.setAttribute("aria-label", "Select");
    for (const level of PICK_LEVELS) {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.textContent = level.label;
        btn.title = level.title;
        btn.dataset.pick = level.id;
        btn.setAttribute("role", "radio");
        btn.addEventListener("click", () => setPickLevel(level.id));
        pickWidget.appendChild(btn);
        pickButtons.set(level.id, btn);
    }
    pickRow.append(pickName, pickWidget);
    modeRow.after(pickRow);

    function setPickLevel(id) {
        if (!pickButtons.has(id)) return;
        for (const [levelId, btn] of pickButtons) {
            btn.classList.toggle("mode-active", levelId === id);
            btn.setAttribute("aria-checked", String(levelId === id));
        }
        if (pickLevel === id) return;
        pickLevel = id;
        clearHoverBox();
        // What is selected now is re-picked at the new level, from the same
        // point, so switching shows what a click there would have chosen.
        if (selection && lastPick) {
            pickAt(lastPick.x, lastPick.y, 0).catch((err) => fail("[GDS] re-picking at the new level failed:", err));
        }
    }
    setPickLevel(pickLevel);

    // ---- Rulers ----
    // Measurements persist once placed and stack up, so there has to be a way to
    // take them down that doesn't involve re-entering the mode that made them. The
    // row only exists while there is something to clear.
    const rulerRow = document.createElement("div");
    rulerRow.className = "lil-controller mode-row ruler-row";
    rulerRow.style.display = "none";
    const rulerName = document.createElement("div");
    rulerName.className = "lil-name";
    rulerName.textContent = "Measurements";
    const rulerWidget = document.createElement("div");
    rulerWidget.className = "lil-widget mode-widget";
    const rulerClearBtn = document.createElement("button");
    rulerClearBtn.type = "button";
    rulerClearBtn.title = "Remove every measurement on the canvas (also Esc, once nothing is being placed)";
    rulerClearBtn.addEventListener("click", () => {
        modulePromise.then((Module) => {
            Module.clearMeasurements();
            refreshRulerRow(Module);
        });
    });
    rulerWidget.appendChild(rulerClearBtn);
    rulerRow.append(rulerName, rulerWidget);
    modeRow.after(rulerRow);

    // Rulers and edge pairs together: the row clears both.
    function annotationCount(Module) {
        return Module.measurementCount() + Module.edgeMeasurementCount();
    }

    function refreshRulerRow(Module) {
        const count = annotationCount(Module);
        rulerRow.style.display = count > 0 ? "" : "none";
        rulerClearBtn.textContent = `Clear ${count}`;
    }

    // ---- Top cell ----
    // A file can hold several top cells (cells nothing else places), and by
    // default every one of them is drawn; each is a root row in the hierarchy.
    // A row's "Show as new top" button draws that cell on its own instead,
    // at its own origin, whether it is one of the file's top cells or a cell
    // placed inside one. The slot is parsed again from the bytes it was loaded
    // from with that cell as the root (see `root` on parseGdsToLayers), so the
    // layer counts, the tree, the search, the ports and the framing all follow
    // it with no special case of their own. While comparing, each layout has
    // its own choice, since the two need not share cell names.
    // Parses the slot again with `name` as its top cell (null for the file's
    // own top cells), keeping the layer visibility and framing the result.
    // Resolves once it is on screen.
    async function setTopCell(name, slotId = "a") {
        const slot = slotOf(slotId);
        if (!slot.source) throw new Error(`No layout is loaded in slot "${slot.id}"`);
        const target = name || null;
        if (target === slot.topCell && slot.workers.length === 0) return;
        const cells = slot.hierarchy && slot.hierarchy.cells;
        if (target && cells && cells.length > 0 && !cells.some((cell) => cell.name === target)) {
            throw new Error(`No cell named "${target}" in this layout`);
        }
        await loadLayout(slot.source, { slot: slot.id, topCell: target }, { reframe: true });
        // The tree was too big to check the name against up front, and the
        // parse fell back to the default.
        if (target && slot.root !== target) throw new Error(`No cell named "${target}" in this layout`);
    }

    function getTopCells(slotId = "a") {
        const slot = slotOf(slotId);
        return { cells: [...slot.topCells], current: slot.root };
    }

    // Back to every top cell, in each layout that had one opened. Escape does
    // this once it has nothing else to take down.
    function resetTopCells() {
        for (const slot of slots) {
            if (slot.loaded && slot.topCell) {
                setTopCell(null, slot.id).catch((err) => {
                    if (err && err.name !== "AbortError") fail("[GDS] top cell switch failed:", err);
                });
            }
        }
    }

    // Rulers are placed by clicking the canvas, and renderer.cpp owns that mouse
    // handling entirely -- this side never sees the result. So the count is re-read
    // after any click that could have finished one. setTimeout(0) rather than
    // handling it inline because it has to run after the whole event dispatch,
    // whichever order the renderer's listener and this one were registered in.
    const glCanvas = els.glCanvas;
    if (glCanvas) {
        glCanvas.addEventListener("mousedown", () => {
            if (currentMode !== "measure") return;
            setTimeout(() => modulePromise.then(refreshRulerRow), 0);
        });

        // ---- Touch: one finger pans, two pinch about their midpoint ----
        //
        // Here rather than in renderer.cpp, where the mouse and wheel handlers
        // live, because Emscripten's touch marshalling never reaches the C++
        // callback on iOS Safari: the events arrive at the canvas, and the
        // handler behind emscripten_set_touchstart_callback does not run.
        // Driving the camera through getCamera/setCamera is the same
        // arithmetic (see zoom_about_canvas_point in renderer.cpp) with
        // nothing between the DOM event and the state it changes.
        //
        // Bound to the host element and filtered by composedPath rather than
        // bound to the canvas: a touch sequence keeps the target it started
        // on, so this sees a whole gesture that began on the layout, and never
        // sees one that began on the control panel -- which is what leaves the
        // layer list scrollable.
        //
        // Fingers are tracked by identifier, never by their index in the touch
        // list: that list is rebuilt on every event, so the slot a gesture
        // started in can hold a different finger a frame later.
        let panId = null;
        let pinch = null;       // { a, b, dist } while two fingers are down
        let lastX = 0, lastY = 0;   // client px: the pan finger, or the midpoint

        // Below this the fingers are close enough that the distance ratio is
        // mostly noise, and one jittery frame would multiply the zoom by an
        // arbitrary amount.
        const MIN_PINCH_PX = 8;

        const touchById = (list, id) => {
            for (const touch of list) if (touch.identifier === id) return touch;
            return null;
        };
        const spread = (a, b) => Math.hypot(a.clientX - b.clientX, a.clientY - b.clientY);
        const onCanvas = (event) => event.composedPath().includes(glCanvas);

        // Holds the world point under a canvas pixel still across a zoom
        // change: the same inverse the vertex shader applies, solved for the
        // pan that puts that point back under the same pixel.
        function zoomAbout(camera, newZoom, pixelX, pixelY) {
            const dx = pixelX - glCanvas.clientWidth / 2;
            const dy = glCanvas.clientHeight / 2 - pixelY;
            const worldX = camera.panX + dx / camera.zoom;
            const worldY = camera.panY + dy / camera.zoom;
            return { zoom: newZoom, panX: worldX - dx / newZoom, panY: worldY - dy / newZoom };
        }

        // Distance mode places its ruler by tapping, which arrives as the
        // compatibility mouse events renderer.cpp already handles, so the
        // gesture is left alone while it is on.
        const touchIdle = () => currentMode === "measure" || !resolvedModule;

        hostElement.addEventListener("touchstart", (event) => {
            if (touchIdle() || !onCanvas(event)) return;
            const touches = event.touches;
            if (touches.length >= 2) {
                // A third finger is ignored rather than reseating the pinch,
                // which would jump the view mid-zoom.
                if (!pinch) {
                    const [a, b] = touches;
                    pinch = { a: a.identifier, b: b.identifier, dist: spread(a, b) };
                    panId = null;
                    lastX = (a.clientX + b.clientX) / 2;
                    lastY = (a.clientY + b.clientY) / 2;
                }
            } else if (touches.length === 1) {
                panId = touches[0].identifier;
                lastX = touches[0].clientX;
                lastY = touches[0].clientY;
            }
            // Without this the browser takes the gesture for page scrolling or
            // its own pinch zoom, whatever touch-action says.
            event.preventDefault();
        }, { passive: false, signal: disposeSignal });

        hostElement.addEventListener("touchmove", (event) => {
            if (touchIdle() || !onCanvas(event)) return;
            let camera = resolvedModule.getCamera();

            if (pinch) {
                const a = touchById(event.touches, pinch.a);
                const b = touchById(event.touches, pinch.b);
                if (a && b) {
                    // Two things at once, and both are wanted: the midpoint
                    // travelling across the glass drags the layout exactly as
                    // one finger would, and the fingers' separation changing
                    // zooms about that midpoint. Panning first, at the
                    // pre-zoom scale, keeps the two independent.
                    const midX = (a.clientX + b.clientX) / 2;
                    const midY = (a.clientY + b.clientY) / 2;
                    camera = {
                        zoom: camera.zoom,
                        panX: camera.panX - (midX - lastX) / camera.zoom,
                        panY: camera.panY + (midY - lastY) / camera.zoom
                    };
                    lastX = midX;
                    lastY = midY;

                    const dist = spread(a, b);
                    if (dist >= MIN_PINCH_PX && pinch.dist >= MIN_PINCH_PX) {
                        const rect = glCanvas.getBoundingClientRect();
                        camera = zoomAbout(camera, camera.zoom * dist / pinch.dist,
                                           midX - rect.left, midY - rect.top);
                        pinch.dist = dist;
                    }
                    // setCamera clamps both zoom and pan and asks for a redraw,
                    // so the next getCamera reads back what was allowed rather
                    // than what was asked for, and nothing drifts.
                    resolvedModule.setCamera(camera.zoom, camera.panX, camera.panY);
                    event.preventDefault();
                }
                return;
            }

            const finger = panId === null ? null : touchById(event.touches, panId);
            if (!finger) return;
            resolvedModule.setCamera(camera.zoom,
                                     camera.panX - (finger.clientX - lastX) / camera.zoom,
                                     camera.panY + (finger.clientY - lastY) / camera.zoom);
            lastX = finger.clientX;
            lastY = finger.clientY;
            event.preventDefault();
        }, { passive: false , signal: disposeSignal });

        // touchend and touchcancel want the same thing: forget the fingers that
        // are gone, and keep whatever gesture the ones still down can support.
        // event.touches is already only the fingers still on the glass.
        const endTouch = (event) => {
            if (pinch) {
                const a = touchById(event.touches, pinch.a);
                const b = touchById(event.touches, pinch.b);
                if (a && b) return;
                // Lifting one finger of a pinch hands the gesture to the other
                // rather than ending it. Otherwise the survivor is picked up as
                // a fresh pan only at its next move, and the view jumps by
                // however far it travelled since the lift.
                const survivor = a || b;
                pinch = null;
                panId = survivor ? survivor.identifier : null;
                if (survivor) {
                    lastX = survivor.clientX;
                    lastY = survivor.clientY;
                }
                return;
            }
            if (panId !== null && !touchById(event.touches, panId)) panId = null;
        };
        hostElement.addEventListener("touchend", endTouch, { signal: disposeSignal });
        hostElement.addEventListener("touchcancel", endTouch, { signal: disposeSignal });

        // iOS Safari answers a two-finger pinch with its own page zoom,
        // delivered as a proprietary GestureEvent rather than through the touch
        // events, and it can do that over an element that has already claimed
        // the gesture with touch-action: none. Refused here so the pinch
        // reaches the touch handlers in renderer.cpp instead -- and refused on
        // the canvas alone, never on the page, so a pinch anywhere else in an
        // embedding page still zooms it. A no-op in every other browser:
        // nothing else fires these.
        for (const type of ["gesturestart", "gesturechange", "gestureend"]) {
            glCanvas.addEventListener(type, (event) => event.preventDefault(), { signal: disposeSignal });
        }
    }

    // Reflects a loaded-file state in a lil-gui button row (used by both the
    // .lyp and marker-file rows). With no file it's a plain load button. Once a
    // file is loaded it shows the filename with an ✕ on the right that unloads
    // it via onUnload. Clicking the filename itself re-opens the dialog to swap
    // in a different file. (The .lyp-* CSS classes are shared by both rows.)
    function setFileChip(controller, name, { idleLabel, idleTitle, unloadTitle, onUnload }) {
        // Remove any ✕ from a previous loaded state before re-deciding.
        const existingX = controller.domElement.querySelector(".lyp-unload");
        if (existingX) existingX.remove();
        controller.domElement.classList.toggle("lyp-loaded", !!name);

        if (!name) {
            controller.name(idleLabel);
            controller.domElement.title = idleTitle;
            return;
        }

        controller.name(name);
        controller.domElement.title = `${name} — click to replace, ✕ to unload`;
        const x = document.createElement("span");
        x.className = "lyp-unload";
        x.textContent = "✕";
        x.title = unloadTitle;
        x.addEventListener("click", (event) => {
            // The ✕ overlays the row's full-width <button> but isn't inside it,
            // so a click here never reaches the load-dialog handler; stopping
            // propagation just makes that explicit.
            event.stopPropagation();
            onUnload();
        });
        controller.domElement.appendChild(x);
    }

    function setLypChip(name) {
        setFileChip(lypController, name, {
            idleLabel: "Load .lyp File",
            idleTitle: "Load a .lyp layer-properties file",
            unloadTitle: "Unload .lyp",
            onUnload: () => {
                modulePromise.then((Module) => {
                    // Empty text clears g_lyp_info and reverts layers to hash colors.
                    Module.loadLypText("");
                    renderLayerList(Module.getLayers());
                });
                hostCall("unloadLyp");
                setLypChip(null);
            }
        });
    }

    function setMarkerChip(name) {
        setFileChip(markerController, name, {
            idleLabel: "Load Marker File (.lyrdb / DRC)",
            idleTitle: "Load a .lyrdb report database or ASCII DRC results database",
            unloadTitle: "Unload marker file",
            onUnload: () => {
                modulePromise.then((Module) => Module.clearMarkers());
                hostCall("unloadMarkers");
                removeMarkerBrowser();
                currentMarkers = null;
                setMarkerChip(null);
            }
        });
    }
    setLypChip(null);
    setMarkerChip(null);

    let layersFolder = null;
    // Every checkbox row and category folder currently in the panel. Kept because
    // a flat checkbox list stops working somewhere around 20 layers and a real PDK
    // has well over 100, so the panel needs to filter, solo and bulk-toggle -- and
    // all four of those act on rows that already exist. Filtering in particular
    // has to show and hide rows in place: destroying and re-adding a hundred
    // lil-gui controllers on every keystroke is far too slow to type against.
    let layerRows = [];
    let layerCategories = [];
    // Whether a filter query is currently narrowing the list, and each category's
    // open/closed state from before it was -- typing opens every folder with a hit
    // (the point of typing is to see the matches, not to then click nine folders
    // open), and clearing the box has to put them back rather than leaving the
    // whole list expanded.
    let layerFilterActive = false;

    // Which layer is soloed, plus the visibility of every layer at the moment it
    // was. Solo is only reversible because of that snapshot: "show everything
    // again" is a different and usually wrong answer, since most of a PDK's layer
    // list is layers you had already turned off on purpose.
    let soloTag = null;
    let soloRestore = null;

    function layerTag(item) {
        return `${item.layer}/${item.datatype}`;
    }

    // The little A / B badge that says which of two loaded layouts something
    // belongs to. Only ever rendered while comparing -- with one layout there
    // is nothing to disambiguate and a chip on every row is just noise.
    function slotChip(slotId) {
        const chip = document.createElement("span");
        chip.className = `slot-chip slot-chip-${slotId}`;
        chip.textContent = slotId.toUpperCase();
        chip.title = slotId === "a"
            ? `Only in ${slots[0].name || "the first layout"}`
            : `Only in ${slots[1].name || "the second layout"}`;
        return chip;
    }

    // One row per (layer, datatype) across both loaded layouts, rather than one
    // per wasm entry -- getLayers() returns 10/0 twice when both layouts have
    // it (see LayerBuffer::source in renderer.cpp).
    //
    // The union, deliberately, not the intersection: a layer only one revision
    // has is exactly what a comparison is looking for, and dropping its row
    // would hide the most interesting thing on screen behind no row at all.
    // `sources` is what the A/B chip reads; a row with both is unchipped.
    function foldLayersByTag(layers) {
        const byTag = new Map();
        for (const layer of layers) {
            const tag = layerTag(layer);
            const slotId = SLOT_IDS[layer.source] || "a";
            const existing = byTag.get(tag);
            if (!existing) {
                byTag.set(tag, { ...layer, sources: [slotId] });
                continue;
            }
            // A layer heavy enough to be striped across parse shards comes
            // back as several entries from the same slot (see planShards),
            // which is a row whose counts add up -- not a second slot. Only
            // the slot list has to stay unique; the chip reads it to say
            // whether a layer is in one layout or both.
            if (!existing.sources.includes(slotId)) existing.sources.push(slotId);
            // Counts are summed so the row's shape count describes the row.
            // Colors, name and group come from the first entry, which
            // getLayers() sorts to be slot A's: both come from the same .lyp,
            // so they agree anyway.
            existing.polygonCount = (existing.polygonCount || 0) + (layer.polygonCount || 0);
            existing.labelCount = (existing.labelCount || 0) + (layer.labelCount || 0);
        }
        return [...byTag.values()];
    }

    // Compact count for a row ("1.2k", "3M") -- the exact number goes in the
    // tooltip. A 260px panel has no room for seven digits per row.
    function fmtCount(n) {
        if (n < 1000) return String(n);
        if (n < 1e6) return `${(n / 1e3).toFixed(n < 1e4 ? 1 : 0)}k`;
        return `${(n / 1e6).toFixed(n < 1e7 ? 1 : 0)}M`;
    }

    // Tints a lil-gui row/folder's 4px left border with a layer's frame color --
    // lil-gui has no built-in color swatch for booleans, so the border is the cue.
    function tintBorder(el, color) {
        if (el) el.style.borderLeft = `4px solid ${color}`;
    }

    // Writes a row's visibility everywhere it's held: the checkbox's own state
    // object, the checkbox on screen, and wasm. Deliberately not via the
    // controller's setValue, which fires onChange -- that path is reserved for the
    // user actually clicking the checkbox, which is what drops the solo snapshot.
    function setRowVisible(Module, row, visible) {
        if (row.state.visible === visible) return;
        row.state.visible = visible;
        row.controller.updateDisplay();
        Module.setLayerVisible(row.item.layer, row.item.datatype, visible);
    }

    // Re-reads every layer row's checkbox from wasm. Needed by the paths that set
    // visibility in bulk without going through the rows themselves -- restoring a
    // saved view (see restoreNamedView) is one -- where the panel would otherwise
    // keep showing the checkboxes of the state it replaced. The reverse of
    // setRowVisible: wasm already holds the value, so this only catches the display
    // up to it.
    function syncLayerRowsFromModule(Module) {
        const visibleByTag = new Map();
        for (const layer of Module.getLayers()) {
            visibleByTag.set(`${layer.layer}/${layer.datatype}`, layer.visible);
        }
        for (const row of layerRows) {
            const visible = visibleByTag.get(layerTag(row.item));
            if (visible === undefined || row.state.visible === visible) continue;
            row.state.visible = visible;
            row.controller.updateDisplay();
        }
        syncCategoryChecks();
    }

    // Re-derives every category's "all" checkbox from the rows under it.
    function syncCategoryChecks() {
        for (const category of layerCategories) {
            const all = category.rows.every((row) => row.state.visible);
            if (category.allState.visible !== all) {
                category.allState.visible = all;
                category.allController.updateDisplay();
            }
        }
    }

    // Drops the solo snapshot: any hand-set visibility makes it describe a state
    // that no longer exists, and restoring to it would undo the change just made.
    function forgetSolo() {
        if (soloTag === null) return;
        soloTag = null;
        soloRestore = null;
        markSoloRow();
    }

    function markSoloRow() {
        for (const row of layerRows) {
            row.controller.domElement.classList.toggle("layer-soloed", layerTag(row.item) === soloTag);
        }
    }

    // Show only this layer; clicking the same layer's S again puts back the
    // visibility set the first click captured.
    function toggleSolo(item) {
        const tag = layerTag(item);
        const restore = soloTag === tag ? soloRestore : null;
        if (restore) {
            soloTag = null;
            soloRestore = null;
        } else {
            soloRestore = new Map(layerRows.map((row) => [layerTag(row.item), row.state.visible]));
            soloTag = tag;
        }
        markSoloRow();
        modulePromise.then((Module) => {
            for (const row of layerRows) {
                const rowTag = layerTag(row.item);
                setRowVisible(Module, row, restore ? restore.get(rowTag) !== false : rowTag === tag);
            }
            syncCategoryChecks();
        });
    }

    // The All / None / Invert row. Scoped to whatever the filter is currently
    // showing, which is what makes the pair worth having: filter to "metal", click
    // None, and you've hidden one family without touching the other ninety layers.
    function applyBulkVisibility(kind) {
        forgetSolo();
        const rows = layerRows.filter((row) => row.matches);
        modulePromise.then((Module) => {
            for (const row of rows) {
                setRowVisible(Module, row, kind === "invert" ? !row.state.visible : kind === "all");
            }
            syncCategoryChecks();
        });
    }

    // Narrows the list to rows whose number, datatype, name or category contains
    // the query. Rows are hidden, not removed, so the visibility state behind them
    // is untouched -- a filter is a view of the list, not an edit to it.
    function applyLayerFilter(text) {
        const query = text.trim().toLowerCase();
        if (query && !layerFilterActive) {
            for (const category of layerCategories) {
                category.wasOpen = !category.folder.domElement.classList.contains("lil-closed");
            }
        }
        layerFilterActive = !!query;

        for (const row of layerRows) {
            row.matches = !query || row.haystack.includes(query);
            row.controller.domElement.style.display = row.matches ? "" : "none";
        }
        for (const category of layerCategories) {
            const matched = category.rows.reduce((n, row) => n + (row.matches ? 1 : 0), 0);
            category.folder.domElement.style.display = matched > 0 ? "" : "none";
            category.folder.title(query
                ? `${category.name}  (${matched} of ${category.rows.length})`
                : `${category.name}  (${category.rows.length})`);
            if (query) category.folder.open();
            else if (!category.wasOpen) category.folder.close();
        }
    }

    // Adds one visibility checkbox for a single (layer, datatype) item to `parent`,
    // with its shape count and a solo button on the right. onSync (optional)
    // refreshes the enclosing category's "all" checkbox after a toggle. Returns the
    // row record the filter/solo/bulk paths above operate on.
    function addLayerRow(parent, item, onSync) {
        const label = item.name
            ? `${item.layer}/${item.datatype} – ${item.name}`
            : `${item.layer}/${item.datatype}`;
        const shapes = item.polygonCount || 0;
        const labels = item.labelCount || 0;
        const state = { visible: item.visible };
        const controller = parent.add(state, "visible")
            .name(label)
            .onChange((visible) => {
                forgetSolo();
                modulePromise.then((Module) => Module.setLayerVisible(item.layer, item.datatype, visible));
                if (onSync) onSync();
            });
        tintBorder(controller.domElement, item.frameColor);
        controller.domElement.classList.add("layer-row");
        controller.domElement.title = [
            label,
            `${shapes.toLocaleString()} shape${shapes === 1 ? "" : "s"}, ` +
            `${labels.toLocaleString()} label${labels === 1 ? "" : "s"}`
        ].join("\n");

        const count = document.createElement("span");
        count.className = "layer-count";
        // A layer with no polygons at all but labels on it -- which real decks do
        // have -- would read as empty behind a bare "0", so those count their text
        // instead and say so with the same T the panel's text toggle uses.
        count.textContent = shapes > 0 ? fmtCount(shapes) : (labels > 0 ? `T${fmtCount(labels)}` : "0");

        const solo = document.createElement("span");
        solo.className = "layer-solo";
        solo.textContent = "S";
        solo.title = "Solo — hide every other layer (click again to restore them)";
        solo.addEventListener("click", (event) => {
            // lil-gui builds a boolean row as a <label> wrapping its checkbox, so
            // without this a click anywhere inside it -- here included -- would also
            // toggle the layer it's meant to solo.
            event.preventDefault();
            event.stopPropagation();
            toggleSolo(item);
        });
        controller.domElement.append(count, solo);
        // A layer only one of the two layouts has: added or removed between
        // the revisions, which is the first thing worth noticing about it.
        if (comparing() && item.sources && item.sources.length === 1) {
            controller.domElement.append(slotChip(item.sources[0]));
        }

        return { controller, state, item, matches: true, haystack: `${label} ${item.group || ""}`.toLowerCase() };
    }

    // The two hand-built rows at the top of the Layers folder: a live filter box
    // and All | None | Invert. Both are built by hand for the same reason the
    // Pan | Distance | Angle row is -- lil-gui has neither a live-updating text field (its
    // string controller only reports on Enter/blur, which is useless for a filter)
    // nor a segmented control -- and both reuse its row classes so they pick up the
    // panel's metrics and theme for free.
    function addLayerListControls(folder) {
        const filterRow = document.createElement("div");
        filterRow.className = "lil-controller layer-filter-row";
        const filterName = document.createElement("div");
        filterName.className = "lil-name";
        filterName.textContent = "Filter";
        const filterWidget = document.createElement("div");
        filterWidget.className = "lil-widget";
        const filterInput = document.createElement("input");
        filterInput.type = "text";
        filterInput.placeholder = "number, name or group";
        filterInput.addEventListener("input", () => applyLayerFilter(filterInput.value));
        filterWidget.appendChild(filterInput);
        filterRow.append(filterName, filterWidget);
        filterRow.title = "Show only layers whose number, datatype, name or group contains this";

        const bulkRow = document.createElement("div");
        bulkRow.className = "lil-controller mode-row layer-bulk-row";
        const bulkName = document.createElement("div");
        bulkName.className = "lil-name";
        bulkName.textContent = "Show";
        const bulkWidget = document.createElement("div");
        bulkWidget.className = "lil-widget mode-widget";
        const BULK = [
            { id: "all", label: "All", title: "Show every layer the filter is showing" },
            { id: "none", label: "None", title: "Hide every layer the filter is showing" },
            { id: "invert", label: "Invert", title: "Flip every filtered layer's visibility" }
        ];
        for (const action of BULK) {
            const btn = document.createElement("button");
            btn.type = "button";
            btn.textContent = action.label;
            btn.title = action.title;
            btn.addEventListener("click", () => applyBulkVisibility(action.id));
            bulkWidget.appendChild(btn);
        }
        bulkRow.append(bulkName, bulkWidget);

        folder.$children.append(filterRow, bulkRow);
    }

    // Rebuilds the layer folder from Module.getLayers() -- {layer, datatype, name,
    // group, fillColor, frameColor, visible}[], all plain scalars/strings (no
    // per-polygon geometry crosses into JS). Layers are keyed on the (layer,
    // datatype) pair and organized into collapsible categories from the .lyp's
    // top-level groups (`group`, e.g. "Metals"): each category folder has an "all"
    // checkbox that toggles every layer under it, plus one checkbox per
    // layer/datatype. Layers with no category (ungrouped, or present in the GDS but
    // absent from the .lyp) go under "Other layers". Called after every
    // load/loadLypText() since either can change the layer set, colors, or
    // visibility.
    function renderLayerList(layers) {
        if (layersFolder) {
            layersFolder.destroy();
        }
        layerRows = [];
        layerCategories = [];
        layerFilterActive = false;
        // The snapshot describes the layer set that's being thrown away, so it
        // can't survive into the next one.
        soloTag = null;
        soloRestore = null;

        // lil-gui folders open by default (dat.gui's were closed) -- keep the
        // panel compact until the user asks for the layer list.
        layersFolder = gui.addFolder("Layers");
        layersFolder.close();
        addLayerListControls(layersFolder);

        // Group by category, preserving getLayers()'s ordering (lyp order first).
        // Ungrouped layers collect under a single trailing "Other layers" bucket.
        const OTHER = "Other layers";
        const categories = new Map();
        for (const layer of foldLayersByTag(layers)) {
            const key = layer.group || OTHER;
            if (!categories.has(key)) categories.set(key, []);
            categories.get(key).push(layer);
        }

        for (const [category, items] of categories) {
            const folder = layersFolder.addFolder(`${category}  (${items.length})`);
            folder.close();
            // The folder's own <div.lil-gui> (title + children) carries a 4px
            // border too.
            tintBorder(folder.domElement, items[0].frameColor);

            const children = [];
            const syncCategory = () => {
                const all = children.every((c) => c.state.visible);
                if (allState.visible !== all) {
                    allState.visible = all;
                    allController.updateDisplay();
                }
            };
            const allState = { visible: items.every((it) => it.visible) };
            const allController = folder.add(allState, "visible")
                .name("◼ all")
                .onChange((visible) => {
                    forgetSolo();
                    modulePromise.then((Module) => {
                        for (const c of children) setRowVisible(Module, c, visible);
                    });
                });
            allController.domElement.title = `Toggle all ${items.length} layers in ${category}`;

            const shapeTotal = items.reduce((n, it) => n + (it.polygonCount || 0), 0);
            folder.$title.title = `${category}: ${items.length} layer${items.length === 1 ? "" : "s"}, ` +
                                  `${shapeTotal.toLocaleString()} shape${shapeTotal === 1 ? "" : "s"}`;

            for (const item of items) {
                children.push(addLayerRow(folder, item, syncCategory));
            }
            layerRows.push(...children);
            layerCategories.push({ name: category, folder, rows: children, allState, allController, wasOpen: false });
        }
    }

    // ---- Hierarchy tree (left panel) ----
    // The design's cell tree, as parseGdsToLayers hands it back (see
    // build_hierarchy in renderer.cpp): a flat cells[] array of
    // {name, polygons, labels, bbox, refs} plus the indices of the top-level
    // cells, where each ref is {cell, count, bbox, xform} -- one entry per
    // distinct cell a parent places, however many times it places it.
    //
    // Rows are built lazily, only when a branch is opened: cells[] describes each
    // cell once, but the tree it spans is the expansion of a DAG, so a mid-sized
    // chip's fully materialized tree is far larger than its library -- and nobody
    // reads more than the few branches they opened.
    const hierarchyPanel = els.hierarchyPanel;
    const hierarchyTree = els.hierarchyTree;
    const hierarchyCount = els.hierarchyCount;
    const hierarchyHide = els.hierarchyHide;
    const hierarchyShowBtn = els.hierarchyShowBtn;
    const hierarchyCrumb = els.hierarchyCrumb;

    let hierarchyModel = null;
    // Open branches and the selected row are keyed by their path of cell names
    // ("TOP/PIXEL/TAP"), not by DOM node: a reload throws every row away, and a
    // path still identifies the same branch in the re-read file, so an edit-and-
    // reload lands back where you were rather than collapsed to the roots.
    const hierarchyExpanded = new Set();
    let hierarchySelectedPath = null;
    let hierarchySelectedRow = null;
    // The selected row's world-space boxes, one per placement it stands for (empty
    // for a cell with no geometry), kept so the canvas outlines can be re-pushed
    // whenever the panel opens or closes -- see syncCellHighlight.
    let hierarchySelectedBoxes = [];
    // Which design the state above belongs to, so opening a different file starts
    // from a clean tree instead of inheriting another design's open branches.
    let hierarchyRootKey = null;
    // Set once the user hides or shows the panel by hand; from then on that
    // decision wins over the default below on every subsequent load.
    let hierarchyUserChoice = null;
    // Mirrors kMaxHierarchyDepth in renderer.cpp. References form a DAG in any
    // valid file, so this only bites a malformed one that closes a loop -- where a
    // branch could otherwise be opened without end.
    const HIERARCHY_MAX_DEPTH = 256;

    // [a, b, c, d, tx, ty] laid out as renderer.cpp's Affine2D: x' = a*x + b*y + tx,
    // y' = c*x + d*y + ty.
    const HIERARCHY_IDENTITY = [1, 0, 0, 1, 0, 0];

    // compose(outer, inner) applied to a point == outer applied to inner applied
    // to it (the JS twin of compose_affine in renderer.cpp).
    function composeXform(outer, inner) {
        return [
            outer[0] * inner[0] + outer[1] * inner[2],
            outer[0] * inner[1] + outer[1] * inner[3],
            outer[2] * inner[0] + outer[3] * inner[2],
            outer[2] * inner[1] + outer[3] * inner[3],
            outer[0] * inner[4] + outer[1] * inner[5] + outer[4],
            outer[2] * inner[4] + outer[3] * inner[5] + outer[5]
        ];
    }

    // A box mapped through a transform, as the box of its four mapped corners --
    // an over-estimate under a non-90° rotation, same as the wasm side's
    // placed_box, and for framing the camera that's immaterial.
    function transformBox(m, box) {
        const corners = [[box.minX, box.minY], [box.maxX, box.minY], [box.minX, box.maxY], [box.maxX, box.maxY]];
        let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
        for (const [x, y] of corners) {
            const wx = m[0] * x + m[1] * y + m[4];
            const wy = m[2] * x + m[3] * y + m[5];
            minX = Math.min(minX, wx);
            maxX = Math.max(maxX, wx);
            minY = Math.min(minY, wy);
            maxY = Math.max(maxY, wy);
        }
        return { minX, maxX, minY, maxY };
    }

    // The boxes to outline for one tree node: one per placement the row stands for.
    // A row is a cell *as one parent places it*, so a cell placed 40 times is 40
    // separate rectangles where the copies actually sit -- the box spanning all 40
    // (which is what the row frames the camera on) mostly encloses other cells'
    // geometry, and drawing that instead says the selected cell is everything in it.
    //
    // Each placement transform maps the child's own frame into the parent's, so its
    // world box is the child cell's own box carried through the placement and then
    // through the parent's transform. Rows over the tree's placement cap (see
    // kMaxRowPlacements in renderer.cpp) carry no transforms; those fall back to the
    // spanning box, since a partial set of copies is worse than an honest envelope.
    function hierarchyBoxes(node, cell, parentXform, spanningBox) {
        const placements = node.placements;
        if (!placements || placements.length < 6 || !cell.bbox) {
            return spanningBox ? [spanningBox] : [];
        }
        const boxes = [];
        for (let i = 0; i + 5 < placements.length; i += 6) {
            const xform = composeXform(parentXform, [
                placements[i], placements[i + 1], placements[i + 2],
                placements[i + 3], placements[i + 4], placements[i + 5]
            ]);
            boxes.push(transformBox(xform, cell.bbox));
        }
        return boxes;
    }

    // Shows/hides the panel. byUser marks the entry points the user drives (the
    // header's ✕, the reopen button, the H key), which is what makes the choice
    // stick across loads.
    function setHierarchyOpen(open, byUser) {
        if (byUser) hierarchyUserChoice = open;
        if (hierarchyPanel) hierarchyPanel.classList.toggle("hidden", !open);
        rootEl.classList.toggle("hierarchy-open", open);
        // Both controls point at the same panel, so both carry its state: the
        // class alone says nothing to a screen reader.
        if (hierarchyShowBtn) hierarchyShowBtn.setAttribute("aria-expanded", String(open));
        if (hierarchyHide) hierarchyHide.setAttribute("aria-expanded", String(open));
        // The outline belongs to the panel: it's the tree pointing at the layout,
        // so with the tree away it would be a dashed rectangle with nothing on
        // screen to explain it. Putting the panel away takes it down, and bringing
        // the panel back puts it up again for whatever row is still selected.
        syncCellHighlight();
    }

    // Pushes the canvas outlines the current state calls for: the selected row's
    // boxes while the panel is open, nothing otherwise. Every change to either half
    // of that -- the selection, the panel's visibility -- goes through here rather
    // than calling into wasm directly, so the two can't disagree.
    function syncCellHighlight() {
        const open = hierarchyPanel && !hierarchyPanel.classList.contains("hidden");
        const boxes = open ? hierarchySelectedBoxes : null;
        modulePromise.then((Module) => {
            if (!boxes || boxes.length === 0) {
                Module.clearCellHighlight();
                return;
            }
            // Flat [minX, minY, maxX, maxY, ...] -- one bulk conversion in wasm
            // rather than a call (and a JS object read) per placement.
            const flat = [];
            for (const box of boxes) flat.push(box.minX, box.minY, box.maxX, box.maxY);
            Module.setCellHighlight(flat);
        });
    }

    // Marks a row selected: the row itself in the panel, and -- via `boxes`, the
    // placements the row stands for (see hierarchyBoxes) -- an outline around each
    // copy of that cell on the canvas. The outlines are the half that survives
    // navigating away: framing a cell says which shapes it is only until the view
    // moves, whereas the boxes stay glued to the geometry, so zooming out to see
    // where the cell sits in the design keeps the answer instead of losing it. Cells
    // with no geometry pass no boxes and draw nothing -- there's no region to point
    // at.
    function hierarchySelect(row, path, boxes) {
        if (hierarchySelectedRow) hierarchySelectedRow.classList.remove("hier-selected");
        hierarchySelectedRow = row;
        hierarchySelectedPath = path;
        hierarchySelectedBoxes = boxes || [];
        row.classList.add("hier-selected");
        syncCellHighlight();
    }

    // Drops the selection entirely (Escape, and every path that replaces the tree).
    // hierarchySelectedPath is cleared too, so a rebuild doesn't re-select it.
    function hierarchyDeselect() {
        if (hierarchySelectedRow) hierarchySelectedRow.classList.remove("hier-selected");
        hierarchySelectedRow = null;
        hierarchySelectedPath = null;
        hierarchySelectedBoxes = [];
        syncCellHighlight();
    }

    function hierarchyTooltip(cell, node, box, boxes) {
        const lines = [cell.name];
        if (node.count > 1) {
            // Only the first copy is walked into, so say so on the row rather than
            // leaving "expand" and "×64" to look like a contradiction. Whether the
            // copies are outlined one by one or covered by a single box is a visible
            // difference on screen, so the row says which it is.
            const each = boxes.length > 1 ? "each outlined" : "outlined as one box, too many to mark separately";
            lines.push(`${node.count} placements here, ${each} (expanding follows the first)`);
        }
        lines.push(`${cell.polygons} own shape${cell.polygons === 1 ? "" : "s"}, ` +
                   `${cell.labels} label${cell.labels === 1 ? "" : "s"}, ` +
                   `${cell.refs.length} child cell${cell.refs.length === 1 ? "" : "s"}`);
        if (cell.ports && cell.ports.length > 0) {
            lines.push(`${cell.ports.length} port${cell.ports.length === 1 ? "" : "s"}: ` +
                       cell.ports.map((p) => p.name).join(", "));
        }
        if (box) {
            lines.push(`${fmtCoord(box.maxX - box.minX)} × ${fmtCoord(box.maxY - box.minY)} µm ` +
                       `at (${fmtCoord((box.minX + box.maxX) / 2)}, ${fmtCoord((box.minY + box.maxY) / 2)}) — ` +
                       `click to zoom to it and outline it (Esc clears)`);
        } else {
            lines.push("empty — no geometry to zoom to");
        }
        return lines.join("\n");
    }

    // Appends a row per entry of `nodes` (ref entries, or the synthetic root
    // entries built in renderHierarchy) to `container`.
    //
    // parentXform maps the parent cell's own coordinates into world space, so a
    // node's world box is its bbox -- which is in the parent's frame, spanning
    // every placement the entry stands for -- mapped through it. Descending
    // instead composes the entry's own xform, the *first* placement's: a cell
    // placed 64 times is one row that frames all 64, and opening it walks into one
    // of them, because there is no single deeper coordinate frame to offer. The
    // per-placement boxes (what selecting the row outlines) are the other side of
    // that same collapse -- see hierarchyBoxes.
    function addHierarchyRows(container, nodes, depth, parentPath, parentXform, parentCell = null) {
        for (const node of nodes) {
            const cell = hierarchyModel.cells[node.cell];
            if (!cell) continue;

            const path = node.pathKey || (parentPath ? `${parentPath}/${cell.name}` : cell.name);
            const box = node.bbox ? transformBox(parentXform, node.bbox) : null;
            const boxes = hierarchyBoxes(node, cell, parentXform, box);
            const childXform = composeXform(parentXform, node.xform);
            const expandable = cell.refs.length > 0 && depth + 1 < HIERARCHY_MAX_DEPTH;

            const row = document.createElement("div");
            row.className = "hier-row";
            row.style.paddingLeft = `${6 + depth * 12}px`;
            if (!box) row.classList.add("hier-boxless");
            // The panel is the main way around a design, so the tree is a real
            // tree to anything reading it: depth is what the indent conveys
            // visually, and aria-expanded is set by setExpanded below.
            row.setAttribute("role", "treeitem");
            row.setAttribute("aria-level", String(depth + 1));
            if (expandable) row.setAttribute("aria-expanded", "false");

            const twisty = document.createElement("span");
            twisty.className = "hier-twisty";
            twisty.textContent = expandable ? "▸" : "";
            const name = document.createElement("span");
            name.className = "hier-name";
            name.textContent = cell.name;
            const count = document.createElement("span");
            count.className = "hier-count";
            if (node.count > 1) count.textContent = `×${node.count}`;
            row.append(twisty, name, count);
            // Only on the roots, and only while comparing: below the top the
            // branch you are in already says which design you are reading.
            if (depth === 0 && comparing()) row.append(slotChip(cell.slot));
            // Every row but the one already drawn alone as the top can be
            // shown as the new top itself (see setTopCell), in the layout it
            // belongs to.
            const owner = slotOf(cell.slot);
            const alone = owner.root === cell.name || (owner.root === null && owner.topCells.length === 1);
            // Hover-only, like Show as new top below.
            const info = document.createElement("button");
            info.type = "button";
            info.className = "hier-info";
            info.textContent = "ⓘ";
            info.title = "Cell details";
            info.setAttribute("aria-label", "Cell details");
            info.addEventListener("click", (event) => {
                event.stopPropagation();
                openCellDetails(cell, node, depth, parentCell);
            });
            row.append(info);
            if (!(depth === 0 && alone)) {
                const open = document.createElement("button");
                open.type = "button";
                open.className = "hier-open";
                open.textContent = "⤒";
                // The button's own title, which the browser shows over the
                // row's: the innermost element with a title is the tooltip.
                open.title = "Show as new top";
                open.setAttribute("aria-label", "Show as new top");
                open.addEventListener("click", (event) => {
                    // The row's own click would frame the cell in the old top.
                    event.stopPropagation();
                    setTopCell(cell.name, owner.id).catch((err) => {
                        if (err && err.name !== "AbortError") fail("[GDS] show as new top failed:", err);
                    });
                });
                row.append(open);
            }
            row.title = hierarchyTooltip(cell, node, box, boxes);

            const children = document.createElement("div");
            children.className = "hier-children hidden";
            // A treeitem's children have to sit in a group for the nesting to be
            // reported, rather than reading as one flat list.
            children.setAttribute("role", "group");
            container.append(row, children);

            let built = false;
            function setExpanded(open) {
                if (!expandable) return;
                if (open && !built) {
                    built = true;
                    addHierarchyRows(children, cell.refs, depth + 1, path, childXform, cell);
                }
                children.classList.toggle("hidden", !open);
                twisty.textContent = open ? "▾" : "▸";
                row.setAttribute("aria-expanded", String(open));
                if (open) hierarchyExpanded.add(path);
                else hierarchyExpanded.delete(path);
            }

            twisty.addEventListener("click", (event) => {
                // The twisty sits inside the row, whose own click moves the
                // camera -- opening a branch shouldn't also fly the view there.
                event.stopPropagation();
                setExpanded(children.classList.contains("hidden"));
            });
            row.addEventListener("click", () => {
                // Selection outlines every placement; the camera still frames all of
                // them at once, since that's the one view that shows the row's whole
                // meaning.
                hierarchyCopyPath = null;
                hierarchySelect(row, path, boxes);
                if (!box) return;
                modulePromise.then((Module) => Module.zoomToBox(box.minX, box.minY, box.maxX, box.maxY));
            });

            // Re-selecting after a rebuild (a reload, or reopening a branch) puts
            // the outlines back without moving the camera -- only a click moves it.
            if (path === hierarchySelectedPath) {
                const copy = path === hierarchyCopyPath && hierarchyCopyBox ? [hierarchyCopyBox] : null;
                hierarchySelect(row, path, copy || boxes);
            }
            if (path === hierarchyScrollPath) row.scrollIntoView({ block: "nearest" });
            // ...except a rebuild the search asked for, which is standing in for the
            // click the user would have made if the row had been on screen: that one
            // frames the cell and scrolls the row it made to it (see revealCell).
            if (path === hierarchyRevealPath) {
                row.scrollIntoView({ block: "center" });
                if (box) modulePromise.then((Module) => Module.zoomToBox(box.minX, box.minY, box.maxX, box.maxY));
            }
            if (hierarchyExpanded.has(path)) setExpanded(true);
        }
    }

    // An instance selected on the canvas opens the tree to its row and
    // outlines only that copy, not every placement the row stands for. Only
    // while the panel is open: a closed panel shows nothing to follow.
    let hierarchyCopyPath = null;
    let hierarchyCopyBox = null;
    let hierarchyScrollPath = null;
    function followSelectionInHierarchy(info) {
        if (!info || info.kind !== "instance" || !hierarchyModel) return;
        if (!hierarchyPanel || hierarchyPanel.classList.contains("hidden")) return;
        const names = info.path.map((step) => step.cell);
        const root = (hierarchyModel.roots || []).map((index) => hierarchyModel.cells[index])
            .find((cell) => cell && cell.name === names[0] && (!comparing() || cell.slot === info.slot));
        if (!root) return;
        names[0] = rootPathKey(root);
        for (let i = 1; i < names.length; i++) hierarchyExpanded.add(names.slice(0, i).join("/"));
        hierarchySelectedPath = names.join("/");
        hierarchyCopyPath = hierarchySelectedPath;
        hierarchyCopyBox = info.bbox;
        hierarchyScrollPath = hierarchySelectedPath;
        try {
            rebuildHierarchyRows();
        } finally {
            hierarchyScrollPath = null;
        }
    }

    // Path the search asked to reveal, consumed by addHierarchyRows as it builds
    // that row (see revealCell). Null at every other moment, so a rebuild for any
    // other reason moves nothing.
    let hierarchyRevealPath = null;

    // Throws the rows away and builds them again from the current model, keeping
    // the open branches and the selection (both are held by path, not by DOM node
    // -- see hierarchyExpanded). Rebuilding rather than reaching into the rows is
    // what makes revealing a cell possible at all: a row for a branch nobody has
    // opened doesn't exist yet, and adding the branch's path to hierarchyExpanded
    // and building again is how it comes to.
    function rebuildHierarchyRows() {
        if (!hierarchyTree || !hierarchyModel) return;
        hierarchySelectedRow = null;
        hierarchySelectedBoxes = [];
        hierarchyTree.textContent = "";

        const cells = hierarchyModel.cells || [];
        const roots = (hierarchyModel.roots || []).filter((index) => cells[index]);
        // Top-level cells are drawn as if referenced once by an invisible parent
        // at the identity transform -- their own coordinates *are* world
        // coordinates, which is exactly what that entry says.
        const rootNodes = roots.map((index) => ({
            cell: index,
            count: 1,
            bbox: cells[index].bbox,
            xform: HIERARCHY_IDENTITY,
            pathKey: rootPathKey(cells[index])
        }));
        addHierarchyRows(hierarchyTree, rootNodes, 0, "", HIERARCHY_IDENTITY);
    }

    // True while a second layout is loaded alongside the first.
    const comparing = () => slots[1].loaded;

    // One tree over both loaded layouts: each design's cells concatenated, with
    // the second's reference indices shifted past the first's so every `refs`
    // entry still names a row of `cells`. Every cell carries the slot it came
    // from, which is what the A/B chips on the root rows read.
    //
    // Merging here rather than giving the panel two trees keeps one selection,
    // one set of open branches and one search over both designs -- and the
    // outlines a selected row draws are world-space boxes either way, so a
    // cell picked out of either design frames correctly with no extra work.
    function mergedHierarchy() {
        const loaded = slots.filter((slot) => slot.loaded && slot.hierarchy);
        if (loaded.length === 0) return null;
        if (loaded.length === 1) {
            const model = loaded[0].hierarchy;
            return { ...model, cells: (model.cells || []).map((cell) => ({ ...cell, slot: loaded[0].id })) };
        }
        // A design too big to browse as a tree suppresses the whole panel, the
        // same as it does on its own: half a comparison's cells is not a tree
        // worth showing, and saying which half is suppressed is more confusing
        // than saying the design is too big.
        if (loaded.some((slot) => slot.hierarchy.omitted)) {
            return {
                cells: [], roots: [], omitted: true,
                cellCount: loaded.reduce((n, slot) => n + (slot.hierarchy.cellCount || 0), 0)
            };
        }
        const cells = [];
        const roots = [];
        for (const slot of loaded) {
            const offset = cells.length;
            for (const cell of slot.hierarchy.cells || []) {
                cells.push({
                    ...cell,
                    slot: slot.id,
                    refs: (cell.refs || []).map((ref) => ({ ...ref, cell: ref.cell + offset }))
                });
            }
            for (const root of slot.hierarchy.roots || []) roots.push(root + offset);
        }
        return {
            cells,
            roots,
            cellCount: cells.length,
            omitted: false,
            portCount: loaded.reduce((n, slot) => n + (slot.hierarchy.portCount || 0), 0),
            kfactory: loaded.some((slot) => slot.hierarchy.kfactory)
        };
    }

    // Rows are keyed by the path of cell names leading to them, which two
    // designs can collide on -- two revisions of one layout have the same top
    // cell name by definition. Rooting each design's paths at its own slot is
    // what keeps their branches, selections and expansions apart.
    function rootPathKey(cell) {
        return comparing() ? `${cell.slot}:${cell.name}` : cell.name;
    }

    // The tree's half of a cell search: cellPathToTarget (cell-search.js, loaded
    // via its own <script> tag) finds the path, and revealCell below opens it.
    function hierarchyPathToCell(target) {
        if (!hierarchyModel) return null;
        return cellPathToTarget(hierarchyModel.cells || [], hierarchyModel.roots || [],
                                target, HIERARCHY_MAX_DEPTH);
    }

    // Opens the tree down to a cell, selects the row and frames it -- what clicking
    // that row would have done, for a row that wasn't on screen to click. False
    // means no top cell places this one (a reference cycle, or a cell the tree's
    // own caps left out), so there is no branch to open.
    function revealCell(target) {
        const path = hierarchyPathToCell(target);
        if (!path) return false;

        const names = path.map((index) => hierarchyModel.cells[index].name);
        // The root's key rather than its bare name, so a revealed cell opens
        // the branch under the design it actually belongs to.
        names[0] = rootPathKey(hierarchyModel.cells[path[0]]);
        // Every ancestor of the target row has to be open for it to exist, and
        // rows are keyed by the path of names leading to them.
        for (let i = 1; i < names.length; i++) {
            hierarchyExpanded.add(names.slice(0, i).join("/"));
        }
        hierarchySelectedPath = names.join("/");
        hierarchyRevealPath = hierarchySelectedPath;
        try {
            rebuildHierarchyRows();
        } finally {
            // Cleared even if a row throws mid-build, so a later rebuild for some
            // unrelated reason can't jump the camera at a stale path.
            hierarchyRevealPath = null;
        }
        return true;
    }

    // Rebuilds the tree from a freshly loaded design (or clears it, for model
    // null -- a load that failed has no hierarchy to browse).
    function renderHierarchy() {
        if (!hierarchyTree) return;
        const model = mergedHierarchy();
        hierarchyModel = model;
        // Every row is about to be thrown away. The selected *path* is kept -- the
        // rows rebuilt below re-select it, which puts the canvas outlines back at
        // the reloaded file's coordinates -- but the boxes themselves are dropped
        // first: if this design has no cell on that path, nothing else would.
        hierarchySelectedRow = null;
        hierarchySelectedBoxes = [];
        syncCellHighlight();
        hierarchyTree.textContent = "";

        const cells = (model && model.cells) || [];
        // Filtered once here so everything below can index cells[] freely -- the
        // omitted case ships no cells at all, and a root that names no cell would
        // otherwise throw somewhere less obvious.
        const roots = ((model && model.roots) || []).filter((index) => cells[index]);
        const cellCount = model ? model.cellCount : 0;

        // .hierarchy-available says there's a tree to show, open or not, which is
        // what the stale banner's left edge keys off (the reopen button sits in
        // the same corner it starts in).
        rootEl.classList.toggle("hierarchy-available", cellCount > 0);

        if (!model || cellCount === 0) {
            if (hierarchyCount) hierarchyCount.textContent = "";
            if (hierarchyShowBtn) hierarchyShowBtn.classList.add("hidden");
            refreshFind(true);
            setHierarchyOpen(false);
            return;
        }
        if (hierarchyShowBtn) hierarchyShowBtn.classList.remove("hidden");
        if (hierarchyCount) hierarchyCount.textContent = `${cellCount} cell${cellCount === 1 ? "" : "s"}`;

        // A different design: drop the previous one's open branches and selection
        // rather than matching them against unrelated cell names.
        const rootKey = roots.map((i) => rootPathKey(cells[i])).join(" ");
        const sameDesign = rootKey === hierarchyRootKey;
        if (!sameDesign) {
            hierarchyRootKey = rootKey;
            hierarchyExpanded.clear();
            hierarchySelectedPath = null;
        }
        // The find box follows the same rule: a reload of the same design keeps the
        // query and re-runs it over what was just read -- a search in progress is
        // part of the working context a reload preserves, alongside the camera and
        // the open branches -- while a different design starts from an empty box.
        refreshFind(!sameDesign);

        if (model.omitted) {
            const note = document.createElement("div");
            note.className = "hier-note";
            note.textContent = `This design has ${cellCount} cells — too many to browse as a tree, so it isn't built.`;
            hierarchyTree.append(note);
            setHierarchyOpen(hierarchyUserChoice === true);
            return;
        }

        // First look at a design: open the top cell, so the panel shows what it's
        // made of instead of a single row you have to click to learn anything.
        if (hierarchyExpanded.size === 0 && roots.length > 0) {
            hierarchyExpanded.add(rootPathKey(cells[roots[0]]));
        }

        rebuildHierarchyRows();

        // Closed by default: the viewport belongs to the layout, and a panel that
        // takes 260px of it should be something you ask for. The rows above are
        // built either way -- they're what makes reopening instant -- and once the
        // panel has been opened by hand it stays open for the rest of the session,
        // including across reloads and other files.
        setHierarchyOpen(hierarchyUserChoice === true);
    }

    // The line over the tree saying which cell is shown as the top, one per
    // layout that has one, each with the way back to the file's own top
    // cells. Rebuilt after every load and unload, which is when it changes.
    function renderHierarchyCrumb() {
        if (!hierarchyCrumb) return;
        hierarchyCrumb.textContent = "";
        // A file's only top cell, picked by name, is the default by another
        // name: nothing to go back to.
        const rooted = slots.filter((slot) => slot.loaded && slot.root &&
            !(slot.topCells.length === 1 && slot.topCells[0] === slot.root));
        hierarchyCrumb.classList.toggle("hidden", rooted.length === 0);
        for (const slot of rooted) {
            const line = document.createElement("div");
            line.className = "hier-crumb";
            if (comparing()) line.append(slotChip(slot.id));
            const name = document.createElement("span");
            name.className = "hier-crumb-name";
            name.textContent = `Top: ${slot.root}`;
            name.title = `${slot.root} is drawn as the top cell`;
            const back = document.createElement("button");
            back.type = "button";
            const home = slot.topCells.length === 1 ? slot.topCells[0] : "all top cells";
            back.textContent = slot.topCells.length === 1 ? `Back to ${home}` : "Back to all";
            back.title = `Draw ${home} again (Esc)`;
            back.addEventListener("click", () => {
                setTopCell(null, slot.id).catch((err) => {
                    if (err && err.name !== "AbortError") fail("[GDS] top cell switch failed:", err);
                });
            });
            line.append(name, back);
            hierarchyCrumb.append(line);
        }
    }

    // Both the ✕ and the reopen button are the user speaking, as is the H key
    // below -- all three go through here so the choice sticks.
    function toggleHierarchy() {
        // Nothing loaded (or nothing to show): don't open an empty panel.
        if (!hierarchyPanel || !hierarchyModel || !hierarchyModel.cellCount) return;
        setHierarchyOpen(hierarchyPanel.classList.contains("hidden"), true);
    }

    if (hierarchyHide) {
        hierarchyHide.addEventListener("click", () => setHierarchyOpen(false, true));
    }
    if (hierarchyShowBtn) {
        hierarchyShowBtn.addEventListener("click", () => setHierarchyOpen(true, true));
    }

    // ---- Find: cells and labels ----
    // One box over the two things in a design that have names: its cells, and the
    // layout's own TEXT labels. Both answer the same question -- "where is the
    // thing called X" -- so they share a box, a result list and a keystroke, with
    // the scope pair saying which name is being matched.
    //
    // Results take the tree's place while a query is up, rather than filtering the
    // rows the way the Layers panel filters its list: the tree is built lazily, so
    // a cell in a branch nobody has opened has no row to show or hide. That is
    // also why choosing a cell *reveals* it -- opens the branches down to it and
    // selects the row (see revealCell) -- instead of just moving the camera and
    // leaving the tree pointing somewhere else entirely.
    const hierarchyFindToggle = els.hierarchyFindToggle;
    const hierarchyFindTwisty = els.hierarchyFindTwisty;
    const hierarchySearchBox = els.hierarchySearch;
    const hierarchySearchInput = els.hierarchySearchInput;
    const hierarchySearchCount = els.hierarchySearchCount;
    const hierarchyResults = els.hierarchyResults;
    const hierarchyScopeCells = els.hierarchyScopeCells;
    const hierarchyScopeLabels = els.hierarchyScopeLabels;

    // Rows past this aren't built. A 260px list is read, not scrolled through by
    // the thousand, and the count line says how many matches were left out -- the
    // same bargain the marker browser's per-category cap makes.
    const MAX_FIND_ROWS = 200;

    // Half-width of the box a chosen label is marked with, in pixels at the zoom it
    // was chosen at. A label has no extent of its own -- its glyphs are drawn at a
    // fixed pixel size, so there is no world-space box to frame -- which is also
    // why choosing one pans without zooming: how much around it you want to see
    // isn't something the label says (the same reasoning as Go to Coordinate).
    const LABEL_MARK_PX = 14;

    // "cells" or "labels".
    let findScope = "cells";
    // The query the list on screen belongs to, so an answer for a query already
    // typed past can't overwrite a newer one.
    let findQuery = "";
    // One record per built row: {element, activate}. Also what the arrow keys walk.
    let findRows = [];
    let findActiveIndex = -1;

    // Opens and closes the fold the box lives in (closed on arrival -- see the
    // markup in viewer-shell.html). Closing clears the query rather than just hiding the
    // box: a result list is the answer to a question the panel would no longer be
    // showing, and leaving one up with nothing on screen to explain it is the same
    // mistake as leaving cell outlines up with the panel away.
    function setFindOpen(open) {
        if (!hierarchySearchBox) return;
        const changed = open !== findIsOpen();
        hierarchySearchBox.classList.toggle("hidden", !open);
        if (hierarchyFindTwisty) hierarchyFindTwisty.textContent = open ? "▾" : "▸";
        // The twisty is decoration; this is what actually announces the state.
        if (hierarchyFindToggle) hierarchyFindToggle.setAttribute("aria-expanded", String(open));

        if (open) {
            // Opening it is asking to type in it -- and so is asking for it again
            // when it's already out (which is what "/" does, see focusFindBox).
            if (hierarchySearchInput) hierarchySearchInput.focus();
            return;
        }
        // Only on the way down, so closing an already-closed box can't wipe a
        // query. Nothing does that today, but runSearch below is not free on a
        // design with a million labels.
        if (!changed) return;
        if (hierarchySearchInput) {
            hierarchySearchInput.value = "";
            hierarchySearchInput.blur();
        }
        runSearch();
    }

    function findIsOpen() {
        return !!(hierarchySearchBox && !hierarchySearchBox.classList.contains("hidden"));
    }

    // The list and the tree are the same slot in the panel.
    function setFindResultsOpen(open) {
        if (!hierarchyResults || !hierarchyTree) return;
        hierarchyResults.classList.toggle("hidden", !open);
        hierarchyTree.classList.toggle("hidden", open);
    }

    function setFindCount(text) {
        if (hierarchySearchCount) hierarchySearchCount.textContent = text;
    }

    function clearFindRows() {
        if (hierarchyResults) hierarchyResults.textContent = "";
        findRows = [];
        findActiveIndex = -1;
    }

    // A line of prose in the list: no matches, or how many were left out.
    function findNote(text) {
        if (!hierarchyResults) return;
        const note = document.createElement("div");
        note.className = "find-note";
        note.textContent = text;
        hierarchyResults.append(note);
    }

    // One result row: `name` on the left, `meta` on the right, `activate(row)` on
    // click or Enter. Rows are appended in the order they're built, which is the
    // order the arrow keys walk them in.
    function addFindRow(name, meta, title, activate, slotId = null) {
        if (!hierarchyResults) return;
        const element = document.createElement("div");
        element.className = "find-row";
        const nameEl = document.createElement("span");
        nameEl.className = "find-name";
        nameEl.textContent = name;
        const metaEl = document.createElement("span");
        metaEl.className = "find-meta";
        metaEl.textContent = meta;
        element.append(nameEl, metaEl);
        // With two layouts loaded one search runs over both, so a hit has to
        // say which design it is in -- two revisions have most of their cell
        // and label names in common, which is exactly what makes an unlabelled
        // list of hits useless here.
        if (slotId && comparing()) element.append(slotChip(slotId));
        element.title = title;
        const index = findRows.length;
        element.addEventListener("click", () => activateFindRow(index));
        hierarchyResults.append(element);
        findRows.push({ element, activate });
    }

    function setFindActive(index) {
        const previous = findRows[findActiveIndex];
        if (previous) previous.element.classList.remove("find-active");
        findActiveIndex = index;
        const row = findRows[index];
        if (!row) return;
        row.element.classList.add("find-active");
        row.element.scrollIntoView({ block: "nearest" });
    }

    function activateFindRow(index) {
        const row = findRows[index];
        if (!row || !row.activate) return;
        setFindActive(index);
        row.activate(row);
    }

    // Arrow keys walk the list and Enter takes the row they're on (the first, if
    // they haven't been used): a list you can only reach with the mouse makes you
    // let go of the keyboard you just typed the query with.
    function stepFindRow(direction) {
        if (findRows.length === 0) return;
        const from = findActiveIndex < 0 ? (direction > 0 ? -1 : 0) : findActiveIndex;
        setFindActive((from + direction + findRows.length) % findRows.length);
    }

    // Re-runs the search from whatever is in the box: every keystroke, a scope
    // switch, and each load.
    function runSearch() {
        if (!hierarchySearchInput) return;
        const query = hierarchySearchInput.value.trim();
        findQuery = query;
        if (!query) {
            clearFindRows();
            setFindResultsOpen(false);
            setFindCount("");
            return;
        }
        setFindResultsOpen(true);
        if (findScope === "labels") runLabelSearch(query);
        else renderCellResults(query);
    }

    function renderCellResults(query) {
        clearFindRows();
        // A design too large for a tree ships no cell names at all (see the
        // omitted case in build_hierarchy), so there is nothing here to match --
        // say which of the two it is rather than answering "no such cell".
        if (hierarchyModel && hierarchyModel.omitted) {
            setFindCount("");
            findNote(`This design's ${hierarchyModel.cellCount} cells are too many for the viewer to hold as a tree, ` +
                     `so it has no cell names to search. Labels still work.`);
            return;
        }

        const cells = (hierarchyModel && hierarchyModel.cells) || [];
        // Best match first -- see rankCellMatches in cell-search.js.
        const matches = rankCellMatches(cells, query);

        setFindCount(matches.length === 0
            ? "no match"
            : `${Math.min(matches.length, MAX_FIND_ROWS)} of ${matches.length} cell${matches.length === 1 ? "" : "s"}`);

        for (const index of matches.slice(0, MAX_FIND_ROWS)) {
            const cell = cells[index];
            // Same shorthand the layer rows use: a cell whose own content is text
            // rather than geometry would otherwise read as empty behind a bare 0.
            const meta = cell.polygons > 0
                ? fmtCount(cell.polygons)
                : (cell.labels > 0 ? `T${fmtCount(cell.labels)}` : "0");
            const title = [
                cell.name,
                `${cell.polygons.toLocaleString()} own shape${cell.polygons === 1 ? "" : "s"}, ` +
                `${cell.labels.toLocaleString()} label${cell.labels === 1 ? "" : "s"}, ` +
                `${cell.refs.length} child cell${cell.refs.length === 1 ? "" : "s"}`,
                "Click to open the tree down to it, frame it and outline every placement"
            ].join("\n");
            addFindRow(cell.name, meta, title, (row) => chooseCell(index, row), cell.slot);
        }
        if (matches.length > MAX_FIND_ROWS) {
            findNote(`… ${matches.length - MAX_FIND_ROWS} more — narrow the query`);
        }
        if (matches.length === 0) findNote(`No cell name contains “${query}”.`);
    }

    // The answer to "where is this cell" is a row in the hierarchy, in context and
    // with its parents opened -- so the tree is what's on screen afterwards, and
    // the list steps aside. The query stays in the box: clicking back into it
    // brings the same list back without retyping.
    function chooseCell(index, row) {
        // The tree goes back on screen *before* the row is built, not after:
        // revealCell scrolls the row it makes into view, and an element inside a
        // display:none container has nowhere to be scrolled to.
        setFindResultsOpen(false);
        if (revealCell(index)) return;

        // No top cell places this one, so there's no branch to open down to it.
        // Said on the row that was clicked rather than as a message elsewhere --
        // which means bringing the list back to say it -- and the row goes inert so
        // it doesn't invite a second try.
        setFindResultsOpen(true);
        row.activate = null;
        row.element.classList.add("find-unreachable");
        row.element.title = `${hierarchyModel.cells[index].name}\n` +
            `No top cell places this one, so the tree has no branch that reaches it.`;
    }

    // Labels live in wasm and never cross back (a full chip's worth of them is far
    // too much to hold twice), so the match itself happens there -- see findLabels
    // in renderer.cpp, which also reports how many matched beyond the ones it
    // returned.
    function runLabelSearch(query) {
        modulePromise.then((Module) => {
            const result = Module.findLabels(query, MAX_FIND_ROWS);
            // The box may have moved on while this was in flight.
            if (query !== findQuery || findScope !== "labels") return;
            renderLabelResults(query, result);
        });
    }

    function renderLabelResults(query, result) {
        clearFindRows();
        const hits = result.hits || [];
        const total = result.total || 0;
        setFindCount(total === 0
            ? "no match"
            : `${hits.length} of ${total.toLocaleString()} label${total === 1 ? "" : "s"}`);

        for (const hit of hits) {
            const tag = hit.name ? `${hit.layer}/${hit.datatype} ${hit.name}` : `${hit.layer}/${hit.datatype}`;
            // Hidden layers are searched too -- the label you're looking for is
            // often on one you turned off -- so the row says when that's the case
            // rather than sending you to a spot with nothing on it.
            const meta = hit.visible ? tag : `${tag} · hidden`;
            const title = [
                hit.text,
                `on layer ${tag}${hit.visible ? "" : " — currently hidden, but the label is still marked"}`,
                `at (${fmtCoord(hit.x)}, ${fmtCoord(hit.y)}) µm — click to pan there and mark it`
            ].join("\n");
            addFindRow(hit.text, meta, title, () => goToLabel(hit), SLOT_IDS[hit.source] || "a");
        }
        if (total > hits.length) {
            findNote(`… ${(total - hits.length).toLocaleString()} more — narrow the query`);
        }
        if (total === 0) findNote(`No label text contains “${query}”.`);
    }

    // Pans to a label and marks it. The list stays up, unlike the cell case: each
    // row here is a candidate to look at, and stepping through them is a series of
    // camera moves, not a change of what the panel is showing.
    function goToLabel(hit) {
        modulePromise.then((Module) => {
            Module.goToPoint(hit.x, hit.y);
            // The layout's own labels are only drawn with the Text toggle on, and
            // it's off by default -- landing on a label and showing nothing is the
            // wrong end to a search, so finding one turns text on rather than
            // explaining why it isn't there. setValue (not the bare flag) so the
            // checkbox and wasm both follow.
            // Quietly, so a search does not change the remembered default.
            if (!actions.showText) setDisplayQuietly(textController, true);
            markLabelHit(Module, hit);
        });
    }

    // The mark goes in the panel's highlight channel -- the same one a selected
    // cell's outlines use -- so Esc takes it down, hiding the panel takes it with
    // it, and pointing at one thing stops pointing at the other. The panel points
    // at one place at a time, so the tree's selection is dropped here rather than
    // left highlighted somewhere off screen.
    function markLabelHit(Module, hit) {
        const zoom = Module.getCamera().zoom;
        const half = LABEL_MARK_PX / (zoom > 0 ? zoom : 1);
        if (hierarchySelectedRow) hierarchySelectedRow.classList.remove("hier-selected");
        hierarchySelectedRow = null;
        hierarchySelectedPath = null;
        hierarchySelectedBoxes = [{
            minX: hit.x - half,
            minY: hit.y - half,
            maxX: hit.x + half,
            maxY: hit.y + half
        }];
        syncCellHighlight();
    }

    function setFindScope(scope) {
        if (findScope === scope) return;
        findScope = scope;
        updateFindScope();
        runSearch();
    }

    // Reflects the scope pair and the box's placeholder, including the case where
    // one side has nothing to search (see renderCellResults).
    function updateFindScope() {
        const cellsAvailable = !!(hierarchyModel && !hierarchyModel.omitted &&
                                  hierarchyModel.cells && hierarchyModel.cells.length > 0);
        if (hierarchyScopeCells) {
            hierarchyScopeCells.classList.toggle("scope-active", findScope === "cells");
            hierarchyScopeCells.setAttribute("aria-pressed", String(findScope === "cells"));
            hierarchyScopeCells.disabled = !cellsAvailable;
            hierarchyScopeCells.title = cellsAvailable
                ? "Search the design's cell names"
                : "This design's cell names aren't held in the viewer — see the note in the panel";
        }
        if (hierarchyScopeLabels) {
            hierarchyScopeLabels.classList.toggle("scope-active", findScope === "labels");
            hierarchyScopeLabels.setAttribute("aria-pressed", String(findScope === "labels"));
        }
        if (hierarchySearchInput) {
            hierarchySearchInput.placeholder = findScope === "labels" ? "label text" : "cell name";
        }
    }

    // Called for every load (see renderHierarchy). `reset` empties the box; either
    // way whatever query is left is re-run, since both haystacks have just been
    // replaced by the file that was read. A design with no cell tree has nothing to
    // search by cell name, so the scope moves to the side that can still answer
    // rather than leaving a box that returns nothing whatever you type.
    function refreshFind(reset) {
        if (reset && hierarchySearchInput) hierarchySearchInput.value = "";
        if (hierarchyModel && hierarchyModel.omitted) findScope = "labels";
        updateFindScope();
        runSearch();
    }

    if (hierarchySearchInput) {
        hierarchySearchInput.addEventListener("input", runSearch);
        // Choosing a cell puts the list away; clicking back into the box is how it
        // comes back, without retyping the query it still holds.
        hierarchySearchInput.addEventListener("focus", () => {
            if (findQuery) setFindResultsOpen(true);
        });
        hierarchySearchInput.addEventListener("keydown", (event) => {
            if (event.key === "Escape") {
                // Escape in a search box undoes the search, and only leaves the box
                // once there's no query left to undo. Stopped here either way, so it
                // never reaches the window handler's Escape -- which takes rulers
                // and outlines off the canvas, and has nothing to do with typing.
                if (hierarchySearchInput.value) {
                    hierarchySearchInput.value = "";
                    runSearch();
                } else {
                    // Nothing left to undo: fold the box away, which is the state
                    // it was found in.
                    setFindOpen(false);
                }
                event.stopPropagation();
            } else if (event.key === "Enter") {
                activateFindRow(findActiveIndex < 0 ? 0 : findActiveIndex);
            } else if (event.key === "ArrowDown") {
                event.preventDefault();
                stepFindRow(1);
            } else if (event.key === "ArrowUp") {
                event.preventDefault();
                stepFindRow(-1);
            }
        });
    }
    if (hierarchyScopeCells) hierarchyScopeCells.addEventListener("click", () => setFindScope("cells"));
    if (hierarchyScopeLabels) hierarchyScopeLabels.addEventListener("click", () => setFindScope("labels"));
    if (hierarchyFindToggle) hierarchyFindToggle.addEventListener("click", () => setFindOpen(!findIsOpen()));
    // Once up front, so the pair reads correctly before the first load rather than
    // waiting for the refreshFind that comes with one.
    updateFindScope();

    // The "/" key: unfolds the box and puts the cursor in it, opening the panel too
    // if that was away. Searching is the one thing in this panel reached for
    // mid-look with a name already in mind, so a fold that has to be found with the
    // mouse first would be a fold in the way -- this is what keeps it out of the
    // way instead.
    function focusFindBox() {
        if (!hierarchySearchInput || !hierarchyModel || !hierarchyModel.cellCount) return;
        if (hierarchyPanel && hierarchyPanel.classList.contains("hidden")) setHierarchyOpen(true, true);
        setFindOpen(true);
        hierarchySearchInput.select();
    }

    // ---- Marker browser (DRC/LVS violation databases) ----
    // The parsed normalized model (see marker-parsers.js) is the JS-side source
    // of truth for the browser UI; wasm only holds the flattened geometry it
    // draws. Rebuilt from scratch on every marker load.
    let currentMarkers = null;
    let markersFolder = null;
    let selectedMarkerId = -1;
    let selectedMarkerRow = null; // the selected item's lil-gui row <div>, if it has one
    const markerItemRows = new Map(); // item id -> row <div> (only the uncapped rows)

    // Browser-wide controls, kept outside the model so they survive re-renders
    // and marker-file swaps within a session. opacity scales the whole overlay's
    // alpha in wasm; hideEmpty filters clean categories (0 violations) out of
    // the panel (they draw nothing anyway).
    const markerUiState = { opacity: 1.0, hideEmpty: false };

    // The GUI's DOM does not survive 100k rows -- cap the rows per category and
    // close with a disabled "… N more" row. Category visibility still covers
    // capped-off items (it lives in wasm per-category), and [ / ] key stepping
    // reaches them too.
    const MAX_MARKER_ROWS_PER_CATEGORY = 200;

    // ---- Ports panel ----
    // The ports gdsfactory / kfactory declared on the design's top cell(s):
    // where the chip connects to the outside, which is what someone opening a
    // photonics component wants to see first. Nested cells' ports are drawn on
    // the canvas (every placement of them -- see collect_world_ports) once
    // zoomed in far enough (see draw_ports), but not listed: a top cell's
    // dozen ports is a list, ten thousand straights' o1/o2 is not. Rebuilt on
    // every load like the hierarchy, and absent entirely for a file with no
    // kfactory metadata.
    let portsFolder = null;
    const MAX_PORT_ROWS = 200;
    const EMPTY_PORTS = {
        xydw: new Float32Array(0), type: new Uint32Array(0), nameChars: new Uint8Array(0),
        nameOffsets: new Uint32Array([0]), typeNames: [], capped: false, count: 0, topCount: 0
    };

    function removePortsPanel() {
        if (!portsFolder) return;
        portsFolder.destroy();
        portsFolder = null;
    }

    // Pushes a load's ports into the renderer (always, so the previous file's
    // are cleared by a file that has none) and rebuilds the panel.
    function applyPorts(Module, ports, hierarchy) {
        Module.setPorts(ports || EMPTY_PORTS);
        renderPortsPanel(ports, hierarchy);
        renderConnectionsPanel(hierarchy);
    }

    // ---- Connections panel ----
    // How the drawn top cell's placements connect, read from where their
    // ports meet (see connectivity.js): one row per connection between
    // components or the cell's own pins, with the routing between them
    // folded into the row. A click outlines every placement the connection
    // runs through. Absent for a top cell none of whose placements has ports.
    let connectionsFolder = null;
    const MAX_CONNECTION_ROWS = 300;

    function removeConnectionsPanel() {
        if (!connectionsFolder) return;
        connectionsFolder.destroy();
        connectionsFolder = null;
    }

    function renderConnectionsPanel(hierarchy) {
        removeConnectionsPanel();
        const cells = (hierarchy && hierarchy.cells) || [];
        const tops = ((hierarchy && hierarchy.roots) || [])
            .map((index) => ({ cell: cells[index], net: cells[index] && parseNetlist(cells[index].netlist) }))
            .filter((top) => top.net);
        if (tops.length === 0) {
            closeSchematic();
            schematicSource = null;
            return;
        }
        // The schematic draws the first top cell with connectivity; the
        // panel, if open, follows the new load.
        schematicSource = { net: tops[0].net, cells, name: tops[0].cell.name };
        if (schematicOpen()) renderSchematic();
        const rows = [];
        let open = 0;
        for (const { cell, net } of tops) {
            const labels = instanceLabels(net, cells);
            if (net.truncated) {
                rows.push({ text: `${cell.name}: too many placements to match`, inert: true });
                continue;
            }
            const { edges, unconnected } = connectivityEdges(net, cells);
            const prefix = tops.length > 1 ? `${cell.name}: ` : "";
            for (const edge of edges) {
                const via = edge.via.map((i) => labels[i]);
                const placements = [edge.a.instance, ...(edge.b ? [edge.b.instance] : []), ...edge.via]
                    .filter((i) => i >= 0);
                // A shortened cell name is spelled out in full in the tooltip.
                const cellNames = [edge.a, edge.b]
                    .filter((end) => end && end.instance >= 0 && !net.instances[end.instance].name)
                    .map((end) => cells[net.instances[end.instance].cell])
                    .filter((c) => c && !labels.includes(c.name))
                    .map((c) => `\n${c.name}`);
                rows.push({
                    text: `${prefix}${endLabel(net, labels, edge.a)} ↔ ${endLabel(net, labels, edge.b)}`,
                    title: (via.length ? `Through ${via.length} routing placement${via.length === 1 ? "" : "s"}: ` +
                        `${via.join(", ")}` : "Port to port") + [...new Set(cellNames)].join(""),
                    boxes: placements.map((i) => net.instances[i].box)
                });
            }
            for (const end of unconnected) {
                open++;
                rows.push({
                    text: `${prefix}${endLabel(net, labels, end)} (unconnected)`,
                    title: "A port that meets no other port",
                    boxes: end.instance >= 0 ? [net.instances[end.instance].box] : []
                });
            }
        }
        const connected = rows.filter((row) => !row.inert && !/\(unconnected\)$/.test(row.text)).length;
        connectionsFolder = gui.addFolder(`Connections (${connected})`);
        connectionsFolder.domElement.title = "How the top cell's placements connect, from where their ports " +
            "meet. Straights, bends and tapers between two parts are folded into one row" +
            (open ? `; ${open} port${open === 1 ? "" : "s"} meet nothing` : "");
        connectionsFolder.close();
        const schematicRow = connectionsFolder.add({ schematic: () => {
            if (schematicOpen()) closeSchematic();
            else openSchematic();
        } }, "schematic").name("Show schematic");
        schematicRow.domElement.title = `Draw ${tops[0].cell.name} as a schematic: a box per component, ` +
            "a line per connection";
        for (const row of rows.slice(0, MAX_CONNECTION_ROWS)) {
            if (row.inert) {
                connectionsFolder.add({ n: () => {} }, "n").name(row.text).domElement.classList.add("marker-more-row");
                continue;
            }
            const controller = connectionsFolder.add({
                show: () => {
                    const boxes = row.boxes.filter((b) => b && b[0] <= b[2])
                        .map(([minX, minY, maxX, maxY]) => ({ minX, minY, maxX, maxY }));
                    syncConnectionHighlight(boxes);
                }
            }, "show").name(row.text);
            controller.domElement.title = `${row.title}. Click to outline the placements it runs through`;
        }
        if (rows.length > MAX_CONNECTION_ROWS) {
            connectionsFolder.add({ m: () => {} }, "m").name(`… ${rows.length - MAX_CONNECTION_ROWS} more`)
                .domElement.classList.add("marker-more-row");
        }
    }

    // ---- Schematic panel ----
    // The top cell's connectivity drawn (see schematic.js): hovering a box
    // outlines its placement on the canvas, clicking selects it there,
    // double-clicking opens its cell as the top, and a placement selected on
    // the canvas marks its box here.
    let schematicSource = null;
    const SVG_NS = "http://www.w3.org/2000/svg";
    const schematicPanel = els.schematicPanel;
    const schematicSvg = els.schematicSvg;
    els.schematicHide?.addEventListener("click", () => closeSchematic());
    els.schematicFit?.addEventListener("click", () => fitSchematic());
    els.schematicExpand?.addEventListener("click", () => {
        const expanded = schematicPanel.classList.toggle("expanded");
        els.schematicExpand.setAttribute("aria-pressed", String(expanded));
        els.schematicExpand.textContent = expanded ? "Shrink" : "Expand";
        els.schematicExpand.title = expanded ? "Make the panel smaller" : "Make the panel larger";
        fitSchematic();
    });

    // The schematic's own camera: the laid-out extent it was fitted to, and
    // the viewBox shown now, changed by the wheel and by dragging.
    let schematicExtent = null;
    let schematicView = null;
    // A small layout is drawn at most this much larger than its SVG units, so
    // two boxes do not fill the panel.
    const SCHEMATIC_MAX_SCALE = 1.4;

    function setSchematicView(view) {
        schematicView = view;
        schematicSvg.setAttribute("viewBox", view.join(" "));
    }

    function fitSchematic() {
        if (!schematicSvg || !schematicExtent) return;
        const [x, y, w, h] = schematicExtent;
        const rect = schematicSvg.getBoundingClientRect();
        const pw = rect.width || 520, ph = rect.height || 300;
        const scale = Math.min(SCHEMATIC_MAX_SCALE, pw / w, ph / h);
        const vw = pw / scale, vh = ph / scale;
        setSchematicView([x + w / 2 - vw / 2, y + h / 2 - vh / 2, vw, vh]);
    }

    if (schematicSvg) {
        const toView = (event) => {
            const rect = schematicSvg.getBoundingClientRect();
            const [vx, vy, vw, vh] = schematicView;
            return [vx + ((event.clientX - rect.left) / rect.width) * vw,
                    vy + ((event.clientY - rect.top) / rect.height) * vh];
        };
        schematicSvg.addEventListener("wheel", (event) => {
            if (!schematicView) return;
            event.preventDefault();
            const [px, py] = toView(event);
            const [vx, vy, vw, vh] = schematicView;
            const k = Math.exp(Math.max(-0.5, Math.min(0.5, event.deltaY * 0.002)));
            // Not past 8x the fitted size either way.
            const [, , ew, eh] = schematicExtent;
            const nw = Math.min(Math.max(vw * k, ew / 8), Math.max(ew, eh * vw / vh) * 8);
            const f = nw / vw;
            setSchematicView([px - (px - vx) * f, py - (py - vy) * f, vw * f, vh * f]);
        }, { passive: false });
        let drag = null;
        schematicSvg.addEventListener("pointerdown", (event) => {
            if (!schematicView || event.button !== 0) return;
            drag = { x: event.clientX, y: event.clientY, view: schematicView.slice(), moved: false, id: event.pointerId };
        });
        schematicSvg.addEventListener("pointermove", (event) => {
            if (!drag) return;
            const ddx = event.clientX - drag.x, ddy = event.clientY - drag.y;
            if (!drag.moved && Math.hypot(ddx, ddy) < 3) return;
            if (!drag.moved) {
                drag.moved = true;
                schematicSvg.setPointerCapture(drag.id);
                schematicSvg.classList.add("panning");
            }
            const rect = schematicSvg.getBoundingClientRect();
            const [vx, vy, vw, vh] = drag.view;
            setSchematicView([vx - ddx * vw / rect.width, vy - ddy * vh / rect.height, vw, vh]);
        });
        const endDrag = (event) => {
            if (!drag) return;
            // A drag is not a click on what it started over.
            if (drag.moved) {
                const swallow = (e) => e.stopPropagation();
                schematicSvg.addEventListener("click", swallow, { capture: true, once: true });
                setTimeout(() => schematicSvg.removeEventListener("click", swallow, { capture: true }), 0);
            }
            schematicSvg.classList.remove("panning");
            if (schematicSvg.hasPointerCapture?.(event.pointerId)) schematicSvg.releasePointerCapture(event.pointerId);
            drag = null;
        };
        schematicSvg.addEventListener("pointerup", endDrag);
        schematicSvg.addEventListener("pointercancel", endDrag);
        schematicSvg.addEventListener("dblclick", (event) => {
            if (event.target === schematicSvg || event.target.classList?.contains("sch-backdrop")) fitSchematic();
        });
    }

    function schematicOpen() {
        return !!schematicPanel && !schematicPanel.classList.contains("hidden");
    }

    function openSchematic() {
        if (!schematicPanel || !schematicSource) return;
        schematicPanel.classList.remove("hidden");
        renderSchematic();
    }

    function closeSchematic() {
        if (!schematicPanel) return;
        schematicPanel.classList.add("hidden");
        if (resolvedModule) resolvedModule.setHoverBox([]);
    }

    function svgEl(name, attrs = {}, text) {
        const el = document.createElementNS(SVG_NS, name);
        for (const [key, value] of Object.entries(attrs)) el.setAttribute(key, String(value));
        if (text !== undefined) el.textContent = text;
        return el;
    }

    const PORT_TYPE_NAMES = { optical: "Optical", electrical: "Electrical", placement: "Placement" };

    function renderSchematic() {
        if (!schematicSvg || !schematicSource) return;
        const { net, cells, name } = schematicSource;
        const { nodes, edges, types, viewBox } = layoutSchematic(net, cells);
        const components = nodes.filter((n) => n.kind === "component").length;
        if (els.schematicTitle) {
            els.schematicTitle.textContent = shortCellName(name);
            els.schematicTitle.title = name;
        }
        if (els.schematicNote) {
            els.schematicNote.textContent = `${components} component${components === 1 ? "" : "s"} · ` +
                `${edges.length} connection${edges.length === 1 ? "" : "s"}`;
        }
        if (els.schematicLegend) {
            els.schematicLegend.replaceChildren(...types.map((type) => {
                const item = document.createElement("span");
                item.className = "sch-legend-item";
                const dot = document.createElement("span");
                dot.className = "sch-legend-dot";
                dot.style.background = portColor(type === "other" ? "" : type);
                item.append(dot, PORT_TYPE_NAMES[type] || "Other");
                return item;
            }));
        }
        schematicSvg.replaceChildren();
        const defs = svgEl("defs");
        const grid = svgEl("pattern", { id: "schGrid", width: 16, height: 16, patternUnits: "userSpaceOnUse" });
        grid.append(svgEl("circle", { cx: 1, cy: 1, r: 0.9, class: "sch-grid-dot" }));
        defs.append(grid);
        schematicSvg.append(defs);
        // A backdrop far larger than anything drawn, for the dot grid and for
        // double-click to fit.
        const [bx, by, bw, bh] = viewBox;
        const pad = Math.max(bw, bh) * 20;
        schematicSvg.append(svgEl("rect", { class: "sch-backdrop", x: bx - pad, y: by - pad,
                                            width: bw + 2 * pad, height: bh + 2 * pad, fill: "url(#schGrid)" }));

        const nodeEls = new Map();
        const edgeLayer = svgEl("g", { class: "sch-edges" });
        const nodeLayer = svgEl("g", { class: "sch-nodes" });
        schematicSvg.append(edgeLayer, nodeLayer);
        const edgeEls = edges.map((edge) => {
            const g = svgEl("g", { class: "sch-link" });
            g.append(svgEl("path", { class: "sch-edge", d: edge.d, stroke: edge.color }));
            // A wider, invisible copy to hover and click.
            g.append(svgEl("path", { class: "sch-edge-hit", d: edge.d }));
            g.append(svgEl("title", {}, edge.via.length
                ? `Through ${edge.via.length} routing placement${edge.via.length === 1 ? "" : "s"}: ` +
                  `${edge.via.join(", ")}. Click to show it on the layout`
                : "Port to port. Click to show it on the layout"));
            g.addEventListener("mouseenter", () => {
                g.classList.add("hot");
                for (const id of edge.ends) nodeEls.get(id)?.classList.add("hot");
            });
            g.addEventListener("mouseleave", () => {
                g.classList.remove("hot");
                for (const id of edge.ends) nodeEls.get(id)?.classList.remove("hot");
            });
            g.addEventListener("click", () => {
                markSchematicNode(null);
                for (const other of schematicSvg.querySelectorAll(".sch-link.picked")) other.classList.remove("picked");
                g.classList.add("picked");
                syncConnectionHighlight(edge.boxes);
            });
            edgeLayer.append(g);
            return { g, edge };
        });

        for (const node of nodes) {
            const g = svgEl("g", { class: `sch-node ${node.kind === "pin" ? "sch-pin" : ""}`, "data-id": node.id });
            nodeEls.set(node.id, g);
            if (node.kind === "pin") {
                const color = node.ports[0].color;
                g.append(svgEl("polygon", { class: "sch-shape", points: node.outline.map((p) => p.join(",")).join(" "),
                                            style: `--port: ${color}` }));
                const tip = node.facing === "right" ? -4 : node.facing === "left" ? 4 : 0;
                g.append(svgEl("text", { class: "sch-pin-label", x: node.x + node.w / 2 + tip,
                                         y: node.y + node.h / 2 + (node.facing === "top" ? 3 : node.facing === "bottom" ? -3 : 0) },
                               node.label));
            } else {
                g.append(svgEl("rect", { class: "sch-shape", x: node.x, y: node.y, width: node.w, height: node.h, rx: 5 }));
                // Centered in what the port names along the top and bottom
                // leave free.
                const topRoom = node.ports.some((p) => p.side === "top") ? 12 : 0;
                const bottomRoom = node.ports.some((p) => p.side === "bottom") ? 12 : 0;
                const cy = node.y + topRoom + (node.h - topRoom - bottomRoom) / 2;
                g.append(svgEl("text", { class: "sch-label", x: node.x + node.w / 2, y: node.sub ? cy - 6 : cy },
                               node.label));
                if (node.sub) {
                    g.append(svgEl("text", { class: "sch-sub", x: node.x + node.w / 2, y: cy + 8 }, node.sub));
                }
            }
            for (const port of node.ports) {
                g.append(svgEl("line", { class: "sch-stub", x1: port.x, y1: port.y, x2: port.sx, y2: port.sy,
                                         stroke: port.color }));
                g.append(svgEl("circle", { class: `sch-port ${port.connected ? "" : "open"}`,
                                           cx: port.connected ? port.x : port.sx, cy: port.connected ? port.y : port.sy,
                                           r: port.connected ? 2.4 : 3, style: `--port: ${port.color}` },
                               undefined));
                const last = g.lastChild;
                last.append(svgEl("title", {}, `${node.name}.${port.name}${port.type ? ` (${port.type})` : ""}` +
                                              (port.connected ? "" : ", meets nothing")));
                if (node.kind === "component") {
                    // The port's name, inside the box next to it.
                    const inset = 8;
                    const attrs = {
                        left: { x: port.x + inset, y: port.y, "text-anchor": "start" },
                        right: { x: port.x - inset, y: port.y, "text-anchor": "end" },
                        top: { x: port.x, y: port.y + inset + 3, "text-anchor": "middle" },
                        bottom: { x: port.x, y: port.y - inset - 3, "text-anchor": "middle" }
                    }[port.side];
                    g.append(svgEl("text", { class: "sch-port-name", ...attrs }, port.name));
                }
            }
            g.append(svgEl("title", {}, node.kind === "pin" ? `Pin ${node.name} of ${name}`
                : `${node.name}${node.cell ? ` (${node.cell})` : ""}\nClick to show it on the layout, double-click to open ` +
                  "its cell as the top cell"));
            g.addEventListener("mouseenter", () => {
                for (const { g: link, edge } of edgeEls) if (edge.ends.includes(node.id)) link.classList.add("lit");
                if (node.box) resolvedModule?.setHoverBox(node.box.slice());
            });
            g.addEventListener("mouseleave", () => {
                for (const { g: link } of edgeEls) link.classList.remove("lit");
                resolvedModule?.setHoverBox([]);
            });
            if (node.box) {
                const [minX, minY, maxX, maxY] = node.box;
                g.addEventListener("click", () => {
                    for (const other of schematicSvg.querySelectorAll(".sch-link.picked")) other.classList.remove("picked");
                    markSchematicNode(node.id);
                    modulePromise.then((Module) => {
                        Module.setCellHighlight([minX, minY, maxX, maxY]);
                        Module.zoomToBox(minX, minY, maxX, maxY);
                    });
                });
                g.addEventListener("dblclick", () => {
                    setTopCell(node.cell, "a").catch((err) => {
                        if (err && err.name !== "AbortError") fail("[GDS] top cell switch failed:", err);
                    });
                });
            }
            nodeLayer.append(g);
        }
        schematicExtent = viewBox;
        fitSchematic();
        markSchematicSelection(selection);
    }

    function markSchematicNode(id) {
        if (!schematicSvg) return;
        for (const g of schematicSvg.querySelectorAll(".sch-node")) {
            g.classList.toggle("sch-selected", g.getAttribute("data-id") === id);
        }
    }

    // A placement in the top cell selected on the canvas marks its box: the
    // one whose placement has the same box.
    function markSchematicSelection(info) {
        if (!schematicOpen() || !schematicSource) return;
        if (!info || info.kind !== "instance" || info.level !== 1) {
            markSchematicNode(null);
            return;
        }
        const { minX, minY, maxX, maxY } = info.bbox;
        const near = (a, b) => Math.abs(a - b) <= 1e-6 * Math.max(1, Math.abs(a));
        const index = schematicSource.net.instances.findIndex(({ box }) =>
            near(box[0], minX) && near(box[1], minY) && near(box[2], maxX) && near(box[3], maxY));
        markSchematicNode(index >= 0 ? `i${index}` : null);
    }

    // A connection's placements, outlined with the hierarchy's dashed boxes
    // and framed.
    function syncConnectionHighlight(boxes) {
        modulePromise.then((Module) => {
            if (boxes.length === 0) {
                Module.clearCellHighlight();
                return;
            }
            const flat = [];
            let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
            for (const b of boxes) {
                flat.push(b.minX, b.minY, b.maxX, b.maxY);
                minX = Math.min(minX, b.minX);
                minY = Math.min(minY, b.minY);
                maxX = Math.max(maxX, b.maxX);
                maxY = Math.max(maxY, b.maxY);
            }
            Module.setCellHighlight(flat);
            Module.zoomToBox(minX, minY, maxX, maxY);
        });
    }

    function renderPortsPanel(ports, hierarchy) {
        removePortsPanel();
        const declared = hierarchy && hierarchy.portCount ? hierarchy.portCount : 0;
        if (!declared) return;

        const cells = hierarchy.cells || [];
        const roots = (hierarchy.roots || []).filter((index) => cells[index]);
        const topPorts = [];
        for (const index of roots) {
            for (const port of cells[index].ports || []) topPorts.push(port);
        }

        // Placements of ports inside placed cells, which the canvas draws but
        // this list leaves out.
        const nested = ports ? Math.max(0, (ports.total || ports.count) - topPorts.length) : 0;
        const plural = (n, word) => `${n.toLocaleString()} ${word}${n === 1 ? "" : "s"}`;

        // The count is of what the list holds, so a file whose ports are all
        // inside placed cells gets no "(0)" over a canvas full of them.
        portsFolder = gui.addFolder(topPorts.length ? `Ports (${topPorts.length})` : "Ports");
        portsFolder.domElement.title = `${plural(declared, "port")} declared in this file's port ` +
            `metadata; the ${topPorts.length} on the top cell are listed here and always drawn`;
        // Open: the list is the design's own interface, and short.
        portsFolder.open();

        if (topPorts.length === 0) {
            const note = portsFolder.add({ n: () => {} }, "n").name("None on the top cell");
            note.domElement.classList.add("marker-more-row");
        }
        if (nested > 0) {
            // Inert, so the sentence has to fit the row: no tooltip to finish it.
            const note = portsFolder.add({ n: () => {} }, "n")
                .name(`${nested.toLocaleString()} more inside cells, not listed`);
            note.domElement.classList.add("marker-more-row");
        }
        for (const port of topPorts.slice(0, MAX_PORT_ROWS)) {
            const label = `${port.name}  (${fmtCoord(port.x)}, ${fmtCoord(port.y)})  ${Math.round(port.angle)}°`;
            // Center on the port and drop the crosshair on it, as Go to
            // Coordinate does -- without telling the host, since nothing was
            // typed for it to answer about.
            const controller = portsFolder.add({
                go: () => modulePromise.then((Module) => {
                    Module.goToPoint(port.x, port.y);
                    Module.flashPoint(port.x, port.y);
                })
            }, "go").name(label);
            const details = [port.type ? `${port.type} port` : "port"];
            if (port.width > 0) details.push(`${fmtCoord(port.width)} µm wide`);
            if (port.layer >= 0) details.push(`layer ${port.layer}/${port.datatype}`);
            details.push("click to center the view on it");
            controller.domElement.title = details.join(", ");
        }
        if (topPorts.length > MAX_PORT_ROWS) {
            const more = portsFolder.add({ m: () => {} }, "m").name(`… ${topPorts.length - MAX_PORT_ROWS} more`);
            more.domElement.classList.add("marker-more-row");
        }
        if (ports && ports.capped) {
            const capped = portsFolder.add({ c: () => {} }, "c")
                .name(`Too many to draw: the canvas shows 1 in ${ports.stride} of the ports inside cells`);
            capped.domElement.classList.add("marker-warning-row");
        }
    }

    function removeMarkerBrowser() {
        if (markersFolder) {
            markersFolder.destroy();
            markersFolder = null;
        }
        markerItemRows.clear();
        selectedMarkerRow = null;
        selectedMarkerId = -1;
    }

    // Marks `item` selected (white emphasis in wasm + row highlight) and zooms
    // the view to its bbox. Geometry-less items (bbox null) just select.
    function selectMarker(Module, item) {
        if (selectedMarkerRow) selectedMarkerRow.classList.remove("marker-selected");
        selectedMarkerRow = markerItemRows.get(item.id) || null;
        if (selectedMarkerRow) selectedMarkerRow.classList.add("marker-selected");
        selectedMarkerId = item.id;
        Module.setSelectedMarker(item.id);
        if (item.bbox) {
            Module.zoomToBox(item.bbox.minX, item.bbox.minY, item.bbox.maxX, item.bbox.maxY);
        }
    }

    // %.4g-ish coordinate for the item rows -- full precision belongs in the
    // tooltip, not a 260px panel.
    function fmtCoord(v) {
        return Number(v.toPrecision(4)).toString();
    }

    function renderMarkerBrowser(model) {
        // Re-renders (e.g. the hide-empty toggle) keep the current selection;
        // fresh loads reset selectedMarkerId first (see the markersLoaded handler).
        const keepSelectedId = selectedMarkerId;
        removeMarkerBrowser();
        selectedMarkerId = keepSelectedId;

        const totalItems = model.categories.reduce((n, c) => n + c.items.length, 0);
        markersFolder = gui.addFolder(`Markers (${totalItems})`);
        markersFolder.open();

        if (model.warnings.length > 0) {
            fail("[GDS] marker warnings:", model.warnings.join(" | "));
            // A count on its own is a dead end -- "2 warnings" does not say
            // whether the file lost half its results or merely used a value
            // type we draw as text. So the count is a folder and the sentences
            // are inside it, rather than living only in a hover title and a
            // console line nobody has open.
            const warningsFolder = markersFolder.addFolder(
                `⚠ ${model.warnings.length} warning${model.warnings.length === 1 ? "" : "s"}`);
            warningsFolder.close();
            warningsFolder.domElement.title = model.warnings.join("\n");
            for (const warning of model.warnings) {
                const row = warningsFolder.add({ w: () => {} }, "w").name(warning);
                row.domElement.classList.add("marker-warning-row");
                row.domElement.title = warning;
            }
        }

        const opacityController = markersFolder.add(markerUiState, "opacity", 0, 1, 0.05).name("Opacity")
            .onChange((value) => modulePromise.then((Module) => Module.setMarkerOpacity(value)));
        opacityController.domElement.title = "Opacity of the whole marker overlay";

        const emptyCount = model.categories.filter((c) => c.items.length === 0).length;
        const hideEmptyController = markersFolder.add(markerUiState, "hideEmpty").name("Hide empty categories")
            .onChange(() => renderMarkerBrowser(model));
        hideEmptyController.domElement.title =
            `Hide categories with 0 violations (currently ${emptyCount} of ${model.categories.length})`;

        model.categories.forEach((cat, categoryIndex) => {
            if (markerUiState.hideEmpty && cat.items.length === 0) return;
            const folder = markersFolder.addFolder(`${cat.name}  (${cat.items.length})`);
            folder.close();
            if (cat.description) folder.domElement.title = cat.description;

            // uiVisible (consulted by stepMarker so [ / ] skips hidden categories)
            // survives re-renders -- wasm keeps the real per-category visibility,
            // so the checkbox must not silently reset out of sync with it.
            // Categories start hidden (matching wasm's MarkerCategoryGL default):
            // the user opts in to the rulechecks they want drawn.
            if (cat.uiVisible === undefined) cat.uiVisible = false;
            const visState = { visible: cat.uiVisible };
            const visController = folder.add(visState, "visible").name("◼ visible")
                .onChange((visible) => {
                    cat.uiVisible = visible;
                    modulePromise.then((Module) => Module.setMarkerCategoryVisible(categoryIndex, visible));
                });
            visController.domElement.title = `Show/hide all ${cat.items.length} markers in ${cat.name}`;

            for (const item of cat.items.slice(0, MAX_MARKER_ROWS_PER_CATEGORY)) {
                const label = item.bbox
                    ? `#${item.label} (${fmtCoord((item.bbox.minX + item.bbox.maxX) / 2)}, ${fmtCoord((item.bbox.minY + item.bbox.maxY) / 2)})`
                    : `#${item.label}`;
                const controller = folder.add({ go: () => modulePromise.then((Module) => selectMarker(Module, item)) }, "go")
                    .name(label);
                controller.domElement.title = [item.note, cat.description].filter(Boolean).join("\n") || label;
                markerItemRows.set(item.id, controller.domElement);
            }
            if (cat.items.length > MAX_MARKER_ROWS_PER_CATEGORY) {
                const more = folder.add({ m: () => {} }, "m")
                    .name(`… ${cat.items.length - MAX_MARKER_ROWS_PER_CATEGORY} more (press [ or ] to step)`);
                more.domElement.classList.add("marker-more-row");
            }
        });

        // Restore the selected item's row highlight after a re-render.
        selectedMarkerRow = markerItemRows.get(selectedMarkerId) || null;
        if (selectedMarkerRow) selectedMarkerRow.classList.add("marker-selected");
    }

    // The [ and ] keys step the selection backward/forward through every item
    // in checked categories (wrapping), including items past the per-category
    // row cap. With no category checked (the default state right after a load),
    // step through everything instead -- the selected marker draws regardless of
    // category visibility, so stepping is never a dead key.
    function stepMarker(direction) {
        if (!currentMarkers) return;
        // Which category the selection sits in decides what [ / ] traverse.
        //
        // Rows stay clickable in a hidden category, and categories start
        // hidden, so selecting a marker in one is the ordinary way in rather
        // than an edge case. Doing that is a focused browse of a single
        // rulecheck: stepping stays inside it and wraps at the ends. Letting
        // it run on into the categories that *are* switched on was the whole
        // complaint -- the selection jumps to an unrelated check, either
        // immediately (the selection is missing from a visible-only list, so
        // findIndex returns -1 and stepping restarts at its first item) or on
        // reaching the end of the one being read.
        //
        // A selection in a visible category still traverses every visible
        // category, which is what the hidden-category skip is for.
        const anchor = currentMarkers.categories.find(
            (cat) => cat.items.some((it) => it.id === selectedMarkerId));
        let items;
        if (anchor && anchor.uiVisible === false) {
            items = anchor.items;
        } else {
            items = [];
            for (const cat of currentMarkers.categories) {
                if (cat.uiVisible === false) continue;
                items.push(...cat.items);
            }
            if (items.length === 0) {
                items = currentMarkers.categories.flatMap((cat) => cat.items);
            }
        }
        if (items.length === 0) return;
        let idx = items.findIndex((it) => it.id === selectedMarkerId);
        idx = idx < 0 ? (direction > 0 ? 0 : items.length - 1) : (idx + direction + items.length) % items.length;
        modulePromise.then((Module) => selectMarker(Module, items[idx]));
    }

    // ---- Right-click menu on the canvas ----
    // Right-clicking the layout offers the coordinate of the pixel that was
    // clicked. Right-click is where "what is this, exactly" lives in every other
    // tool, and it needs nothing to have been read beforehand -- unlike a shortcut,
    // which only helps someone who already knows it's there.
    //
    // VS Code shows its own menu over a webview, but its preload skips that when
    // the page has already called preventDefault ("Extension code has already
    // handled this event"), which is what makes a menu of our own possible at all.
    // It only covers the canvas: right-clicking the panels still gets VS Code's
    // menu, since a coordinate means nothing there.
    const copyToastEl = els.copyToast;
    let copyToastTimer = 0;
    function showCopyToast(text) {
        if (!copyToastEl) return;
        copyToastEl.textContent = text;
        copyToastEl.classList.remove("hidden");
        clearTimeout(copyToastTimer);
        copyToastTimer = setTimeout(() => copyToastEl.classList.add("hidden"), 1800);
    }

    const canvasMenuEl = els.canvasMenu;
    const canvasMenuCopyEl = els.canvasMenuCopy;
    const canvasMenuValueEl = canvasMenuEl && canvasMenuEl.querySelector(".menu-value");
    // The text the open menu is offering, captured when it opened. Held here rather
    // than re-read on click because the click happens after the pointer has moved
    // off the spot -- onto the menu item -- and the coordinate has to stay the one
    // that was right-clicked.
    let canvasMenuText = "";

    function hideCanvasMenu() {
        if (canvasMenuEl) canvasMenuEl.classList.add("hidden");
    }

    function showCanvasMenu(canvasX, canvasY, text) {
        if (!canvasMenuEl) return;
        canvasMenuText = text;
        if (canvasMenuValueEl) canvasMenuValueEl.textContent = text;
        // Unhide first: the menu has no size to measure while it's display:none.
        canvasMenuEl.classList.remove("hidden");
        // Keep it on screen -- a right-click near the bottom or right edge would
        // otherwise open a menu that runs off it.
        // Clamped to the canvas, not to the window: the menu is positioned
        // inside the shadow root, so its coordinates are canvas-relative, and
        // an embedded viewer is a box on a page rather than the page itself.
        const margin = 4;
        const maxLeft = glCanvas.clientWidth - canvasMenuEl.offsetWidth - margin;
        const maxTop = glCanvas.clientHeight - canvasMenuEl.offsetHeight - margin;
        canvasMenuEl.style.left = Math.max(margin, Math.min(canvasX, maxLeft)) + "px";
        canvasMenuEl.style.top = Math.max(margin, Math.min(canvasY, maxTop)) + "px";
        // Focus makes Enter and Escape work without a second reach for the mouse,
        // and lights the row the way hovering it does.
        if (canvasMenuCopyEl) canvasMenuCopyEl.focus();
    }

    if (glCanvas && canvasMenuEl && canvasMenuCopyEl) {
        glCanvas.addEventListener("contextmenu", (event) => {
            // Nothing to offer until the renderer is up (there's no camera yet, so
            // no coordinate) -- leave the event alone and let VS Code's menu open,
            // rather than swallowing the click for a menu that can't answer.
            if (!resolvedModule) return;
            event.preventDefault();
            // Canvas-relative, because that is what the renderer means by a
            // screen pixel (see getCoordinateTextAt) and what the menu is
            // positioned in. clientX/Y are the same thing only for a viewer
            // that starts at the top-left of the page and fills it.
            const rect = glCanvas.getBoundingClientRect();
            const canvasX = event.clientX - rect.left;
            const canvasY = event.clientY - rect.top;
            showCanvasMenu(canvasX, canvasY,
                           resolvedModule.getCoordinateTextAt(canvasX, canvasY));
        });

        canvasMenuCopyEl.addEventListener("click", () => {
            const text = canvasMenuText;
            hideCanvasMenu();
            copyText(text).then(
                () => showCopyToast("Copied \u2014 " + text),
                (err) => {
                    // Same failure the debug log's Copy button guards against -- the
                    // Clipboard API can be blocked in a sandboxed webview. There's no
                    // select-and-Ctrl-C fallback for a number that isn't on the page
                    // as selectable text, so the toast has to carry it: it stays up
                    // long enough to read and to retype.
                    fail("[GDS] clipboard write failed for coordinate:", err);
                    showCopyToast("Couldn't copy \u2014 " + text);
                }
            );
        });

        // Everything that means "not that, then": a click anywhere else (capture
        // phase, so a click on the canvas closes the menu before the renderer acts
        // on it), zooming or panning the layout out from under it, and leaving the
        // webview. Escape is handled with the other keys below.
        window.addEventListener("pointerdown", (event) => {
            // composedPath() rather than event.target: this listener sits on
            // window, outside the shadow root, so by the time a pointerdown
            // inside the viewer arrives here it has been retargeted to the
            // <gds-lens> host -- the menu never "contains" it. That closed the
            // menu (display: none) on the press that was landing on the menu
            // item, so the button never got a click and the copy never ran.
            if (!event.composedPath().includes(canvasMenuEl)) hideCanvasMenu();
        }, { capture: true, signal: disposeSignal });
        window.addEventListener("wheel", hideCanvasMenu, { passive: true, signal: disposeSignal });
        window.addEventListener("resize", hideCanvasMenu, { signal: disposeSignal });
        window.addEventListener("blur", hideCanvasMenu, { signal: disposeSignal });
    }

    // ---- Click to inspect ----
    // In Pan mode a click (a press and release that did not drag) selects the
    // shape under the pointer whose outline is nearest it, outlines it, and
    // describes it in the card. Clicking the same spot again steps to the next
    // shape there, and empty space or Escape clears it. While the Text toggle
    // is on, the layout's text labels are picked the same way, where their
    // text is drawn.
    //
    // The renderer cannot say what is under a point: its geometry is flattened
    // into per-layer GPU buffers with no record of which cell drew what. So
    // each slot gets an inspect worker of its own on its first click, which
    // reads the slot's bytes again and keeps them as a hierarchy (see
    // inspect.hpp in the engine). It lives until that slot's layout is
    // replaced or unloaded.

    // How far a press can travel and still count as a click rather than a
    // drag, and how close a second click has to land to step down through the
    // shapes under the first rather than start again. CSS pixels.
    const CLICK_SLOP_PX = 4;
    // How close to a shape's edge a click counts as on it, so a hairline wire
    // can be picked without zooming in until it is wide. CSS pixels.
    const PICK_TOLERANCE_PX = 3;
    // How far from an edge, in screen pixels, a click in Angle mode still
    // picks it. Wider than a shape pick: you aim at a 1 px line.
    const EDGE_PICK_PX = 8;
    // Shapes returned per layout per click, nearest outline first. Deeper than anyone
    // steps through by clicking; it bounds what one click copies back.
    const MAX_PICK_HITS = 64;

    const inspectCardEl = els.inspectCard;
    // The selected shape (a ShapeInfo, see types/gds-lens.d.ts), the point it
    // was picked at, and the stack of shapes there it is one of.
    let selection = null;
    // The rest of a Shift+click multi-selection, oldest first; `selection`
    // is the one picked last, which the card describes.
    let extraSelections = [];
    let lastPick = null;
    // Bumped by every pick and every clear, so an answer that arrives after a
    // newer click (or after Escape) is dropped rather than applied.
    let pickGeneration = 0;

    // The slot's inspect worker, started on first use. Resolves to a function
    // that runs one query on it.
    //
    // Two Workers, one after the other (see wasm-worker.js): one reads the
    // layout and hands back the index it built, and is terminated; a fresh
    // one takes the index and answers clicks. Reading needs the whole file as
    // gdstk objects, and a wasm heap never shrinks, so the Worker that stays
    // up must not be the one that read it.
    function inspectorFor(slot) {
        if (slot.inspector) return slot.inspector.ready;
        const pending = new Map();
        let nextId = 0;
        const inspector = { worker: null, pending, ready: null, grid: 0.001 };
        slot.inspector = inspector;
        // A Worker for this inspector that reports its own messages through
        // `handle`, and is forgotten if the inspector has been dropped.
        const start = (handle, reject) => {
            const worker = createParseWorker();
            inspector.worker = worker;
            worker.onerror = (err) => reject(new Error(err.message || "the inspect worker failed to start"));
            worker.onmessage = (event) => {
                const message = event.data;
                if (message.type === "gdsLog") {
                    appendDebugLine("[inspect] " + message.text, message.level === "error");
                } else if (slot.inspector === inspector) {
                    handle(message, worker);
                }
            };
            return worker;
        };
        inspector.ready = new Promise((resolve, reject) => {
            const answer = (message) => {
                if (message.type === "inspectReady") {
                    if (!message.ok) {
                        reject(new Error(message.error || "the layout could not be indexed"));
                        return;
                    }
                    resolve((x, y, tolerance, ranks, labelPx) => new Promise((done) => {
                        const id = nextId++;
                        pending.set(id, done);
                        inspector.worker.postMessage({ type: "inspectAt", id, x, y, tolerance, ranks, labelPx,
                                                       limit: MAX_PICK_HITS });
                    }));
                } else if (message.type === "inspectHits") {
                    const done = pending.get(message.id);
                    pending.delete(message.id);
                    if (done) done(message);
                }
            };
            const read = (message, reader) => {
                if (message.type !== "inspectSnapshot") return;
                reader.terminate();
                if (!message.ok) {
                    reject(new Error(message.error || "the layout could not be read"));
                    return;
                }
                trace("[GDS] inspect index for slot", slot.id, "built:", message.polygons, "polygons,",
                      message.placements, "placements,", message.labels, "labels");
                inspector.grid = message.grid;
                const snapshot = message.snapshot;
                // Hits name property lists by id (see property_json.hpp). The
                // table stays here, where the card is drawn; the answering
                // Worker never needs it.
                inspector.propertyLists = parsePropertyJson(snapshot.propertyLists) || [];
                snapshot.propertyLists = "";
                const transfer = ["roots", "counts", "xy", "starts", "tagIndex", "tags", "placements", "labels",
                                  "text", "reps", "boxes"].map((name) => snapshot[name].buffer);
                try {
                    start(answer, reject).postMessage({ type: "inspectRestore", snapshot, debug: traceToConsole },
                                                      transfer);
                } catch (err) {
                    reject(err);
                }
            };
            // The layout as drawn: the bytes it was loaded from, expanded if
            // they were gzipped, read with the same top cell the parse used.
            const bytes = slot.source;
            const expanded = looksGzipped(bytes)
                ? decodeLayoutBytes(bytes, MAX_LAYOUT_BYTES).then((decoded) => {
                    if (!decoded.ok) throw new Error(describeDecodeFailure(decoded));
                    return decoded.bytes;
                })
                : Promise.resolve(bytes);
            expanded.then((plain) => {
                if (slot.inspector !== inspector) return;
                const transfer = fileCopyFor(plain);
                start(read, reject).postMessage(
                    { type: "inspect", fileData: transfer, root: slot.root, debug: traceToConsole }, [transfer]);
            }).catch(reject);
        });
        // A rejection here is reported by the pick that asked; this keeps the
        // one nobody awaits (a slot reloaded mid-build) from being unhandled.
        inspector.ready.then(() => { inspector.settled = true; }, () => {});
        return inspector.ready;
    }

    // Lets go of a slot's inspect worker, for when what it indexed is gone.
    function dropInspector(slot) {
        if (!slot.inspector) return;
        slot.inspector.worker?.terminate();
        for (const done of slot.inspector.pending.values()) done({ hits: [], total: 0 });
        slot.inspector = null;
    }

    // Every shape under a world point across the loaded layouts, the one
    // whose outline is nearest the point first (see Index::query in
    // inspect.cpp for why), then a label before a shape, then the smaller,
    // then the renderer's draw order: later layers are drawn over earlier
    // ones. Layers that are not drawn -- hidden, or in a layout crossfaded
    // fully out -- are skipped, and labels are only looked for while the
    // Text toggle draws them, at the zoom they are drawn at.
    //
    // `tolerancePx` widens the reach, and `labels: false` leaves labels out,
    // for the edge picker.
    async function shapesAt(Module, x, y, { tolerancePx = PICK_TOLERANCE_PX, labels = true } = {}) {
        const stack = Module.getLayerStack();
        const zoom = Module.getCamera().zoom;
        const tolerance = tolerancePx / zoom;
        const labelPx = labels && actions.showText ? 1 / zoom : 0;
        const asks = slots.filter((slot) => slot.loaded && slot.source).map(async (slot) => {
            const ranks = [];
            stack.forEach((entry, rank) => {
                if (entry.source === slot.index) ranks.push(packTag(entry.layer, entry.datatype), rank);
            });
            if (ranks.length === 0) return [];
            const query = await inspectorFor(slot);
            const answer = await query(x, y, tolerance, ranks, labelPx);
            const byTag = new Map();
            for (let i = 0; i < ranks.length; i += 2) byTag.set(ranks[i], ranks[i + 1]);
            return answer.hits.map((hit) => ({
                ...hit, slot, rank: byTag.get(packTag(hit.layer, hit.datatype)) ?? -1
            }));
        });
        const hits = (await Promise.all(asks)).flat();
        const isLabel = (hit) => (hit.kind === "label" ? 1 : 0);
        hits.sort((a, b) => (a.edgeDistance - b.edgeDistance) || (isLabel(b) - isLabel(a)) ||
                            (a.area - b.area) || (b.rank - a.rank));
        return hits;
    }

    // Digits for a value in µm: as many as the file's database unit has, so a
    // coordinate reads exactly as it is stored (0.001 µm for the usual 1 nm
    // unit), with trailing zeros dropped. The panel's own fmtCoord rounds to
    // four significant figures, which turns 12345.678 into 12350.
    function unitDecimals(grid) {
        if (!(grid > 0)) return 3;
        return Math.max(0, Math.min(9, Math.ceil(-Math.log10(grid) - 1e-9)));
    }
    function fmtUm(value, decimals) {
        const fixed = Number(value.toFixed(decimals));
        return String(Object.is(fixed, -0) ? 0 : fixed);
    }

    // How a path step was reached, when its parent places it more than once:
    // "#2" for the second of several references to the same cell, "[2,1]" for
    // a copy in an array (column, row), "[5]" for one in a listed repetition.
    function placementLabel(step) {
        const parts = [];
        if (step.siblings > 1) parts.push(`#${step.sibling + 1}`);
        if (step.copies > 1) parts.push(step.column >= 0 ? `[${step.column},${step.row}]` : `[${step.copy}]`);
        return parts.length > 0 ? parts.join(" ") : null;
    }

    // The box a selected label's text is drawn in, as pixel offsets from its
    // anchor (y up), for the outline and the card's placement. Kept off the
    // ShapeInfo, which describes the label rather than how it is drawn.
    const labelBoxes = new WeakMap();

    // A query hit as the ShapeInfo the card, getSelection and gds-select share.
    function describeHit(Module, hit, index, count) {
        const layerRow = Module.getLayers().find((l) =>
            l.source === hit.slot.index && l.layer === hit.layer && l.datatype === hit.datatype);
        // Hits name property lists by id into the table the index came with.
        const lists = (hit.slot.inspector && hit.slot.inspector.propertyLists) || [];
        const listOf = (id) => (id > 0 && lists[id - 1]) || null;
        const path = Array.from(hit.path, (step) => {
            const [minX, minY, maxX, maxY] = step.box;
            const out = { cell: step.cell, placement: placementLabel(step), box: { minX, minY, maxX, maxY } };
            const cellProperties = listOf(step.cellProperties);
            const referenceProperties = listOf(step.referenceProperties);
            if (cellProperties) out.cellProperties = cellProperties;
            if (referenceProperties) out.referenceProperties = referenceProperties;
            return out;
        });
        const common = {
            slot: hit.slot.id,
            layer: hit.layer,
            datatype: hit.datatype,
            layerName: layerRow ? layerRow.name : "",
            color: layerRow ? layerRow.frameColor : "",
            fillColor: layerRow ? layerRow.fillColor : "",
            cell: path[path.length - 1].cell,
            path,
            pathText: path.map((step) => step.placement ? `${step.cell} ${step.placement}` : step.cell).join(" > ")
        };
        const properties = listOf(hit.properties);
        if (properties) common.properties = properties;
        const unit = hit.slot.inspector ? hit.slot.inspector.grid : 0.001;
        if (hit.kind === "label") {
            const x = hit.points[0], y = hit.points[1];
            const info = {
                kind: "label",
                ...common,
                text: hit.text,
                anchor: { x, y },
                rotation: hit.rotation,
                magnification: hit.magnification,
                bbox: { minX: x, minY: y, maxX: x, maxY: y },
                width: 0,
                height: 0,
                area: 0,
                perimeter: 0,
                vertexCount: 1,
                points: [x, y],
                index,
                count,
                unit
            };
            labelBoxes.set(info, Array.from(hit.box));
            return info;
        }
        const pts = Array.from(hit.points);
        let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
        let perimeter = 0;
        const n = pts.length / 2;
        for (let k = 0; k < n; k++) {
            const x = pts[2 * k], y = pts[2 * k + 1];
            minX = Math.min(minX, x);
            maxX = Math.max(maxX, x);
            minY = Math.min(minY, y);
            maxY = Math.max(maxY, y);
            const m = k + 1 === n ? 0 : k + 1;
            perimeter += Math.hypot(pts[2 * m] - x, pts[2 * m + 1] - y);
        }
        return {
            kind: "polygon",
            ...common,
            bbox: { minX, minY, maxX, maxY },
            width: maxX - minX,
            height: maxY - minY,
            area: hit.area,
            perimeter,
            vertexCount: n,
            points: pts,
            index,
            count,
            unit
        };
    }

    // The name a layout gives the placement at path step `i` of a hit: the
    // string in property 0 of the reference, which is where the common
    // Python layout tools store an instance's name in both GDSII and OASIS.
    // null when it has none.
    function instanceName(hit, i) {
        const id = hit.path[i] && hit.path[i].referenceProperties;
        const lists = (hit.slot.inspector && hit.slot.inspector.propertyLists) || [];
        const list = (id > 0 && lists[id - 1]) || null;
        const named = list && list.find((p) => p.attr === 0 && !p.binary && typeof p.value === "string" && p.value);
        return named ? named.value : null;
    }

    // Which path step a click at `mode` selects for a hit: a step index (1
    // is the placement in the top cell), or null for the shape itself. A
    // shape in the top cell's own geometry has no placement, so it is
    // selected as itself at every level.
    function levelFor(hit, mode) {
        if (mode === "shape" || hit.path.length < 2) return null;
        if (mode === "auto") {
            for (let i = 1; i < hit.path.length; i++) {
                if (instanceName(hit, i)) return i;
            }
        }
        return 1;
    }

    // One placement, however many of its shapes are under the point.
    function placementKey(hit, level) {
        const steps = hit.path.slice(1, level + 1).map((s) => `${s.cell}#${s.sibling}@${s.copy}`);
        return `${hit.slot.id}|${steps.join("/")}`;
    }

    // The things a click at `mode` can select, nearest first: each hit's
    // shape or placement, a placement listed once however many hits share
    // it, so clicking again steps to the next placement rather than through
    // the same one's shapes.
    function targetsFor(hits, mode) {
        const out = [];
        const seen = new Set();
        for (const hit of hits) {
            const level = levelFor(hit, mode);
            if (level !== null) {
                const key = placementKey(hit, level);
                if (seen.has(key)) continue;
                seen.add(key);
            }
            out.push({ hit, level });
        }
        return out;
    }

    // The hit each selection was made from, so the card's path and
    // Alt+click can move to another level of the same placement.
    const selectionHits = new WeakMap();

    // A pick target as the ShapeInfo the card and the events share.
    function describeTarget(Module, target, index, count) {
        const info = target.level === null
            ? describeHit(Module, target.hit, index, count)
            : describeInstance(Module, target.hit, target.level, index, count);
        selectionHits.set(info, target.hit);
        return info;
    }

    // The placement at path step `level` of a hit, as a ShapeInfo of kind
    // "instance": its box stands in for the polygon, and the layer fields
    // still name the shape the click landed on.
    function describeInstance(Module, hit, level, index, count) {
        const shape = describeHit(Module, hit, index, count);
        const path = shape.path.slice(0, level + 1);
        const step = path[level];
        const [minX, minY, maxX, maxY] = hit.path[level].box;
        const width = maxX - minX, height = maxY - minY;
        const info = {
            ...shape,
            kind: "instance",
            cell: step.cell,
            path,
            pathText: path.map((s) => s.placement ? `${s.cell} ${s.placement}` : s.cell).join(" > "),
            bbox: { minX, minY, maxX, maxY },
            width,
            height,
            area: width * height,
            perimeter: 2 * (width + height),
            vertexCount: 4,
            points: [minX, minY, maxX, minY, maxX, maxY, minX, maxY],
            level
        };
        delete info.properties;
        const name = instanceName(hit, level);
        if (name) info.instanceName = name;
        if (step.referenceProperties) info.properties = step.referenceProperties;
        return info;
    }

    // Moves the selection to another level of the hit it was made from:
    // `level` a path step, or null for the shape itself.
    function selectLevel(info, level) {
        const hit = selectionHits.get(info);
        if (!hit || !resolvedModule) return;
        pickGeneration++;
        if (level !== null && (level < 1 || level >= hit.path.length)) return;
        applySelection(describeTarget(resolvedModule, { hit, level }, 0, 1));
    }

    // A pointer event's position in world coordinates, with the camera it was
    // read under.
    function canvasToWorld(event) {
        const rect = glCanvas.getBoundingClientRect();
        const camera = resolvedModule.getCamera();
        const x = camera.panX + (event.clientX - rect.left - glCanvas.clientWidth / 2) / camera.zoom;
        const y = camera.panY + (glCanvas.clientHeight / 2 - (event.clientY - rect.top)) / camera.zoom;
        return { x, y, camera };
    }

    // The polygon edge nearest a world point, within EDGE_PICK_PX on screen,
    // as {x0, y0, x1, y1}; or null. Exact: the inspect Worker hands back each
    // shape's outline in the file's own coordinates, not what the screen shows.
    async function edgeAt(Module, x, y) {
        const zoom = Module.getCamera().zoom;
        const hits = await shapesAt(Module, x, y, { tolerancePx: EDGE_PICK_PX, labels: false });
        let best = null;
        let bestDist2 = (EDGE_PICK_PX / zoom) ** 2;
        for (const hit of hits) {
            if (hit.kind === "label") continue;
            const pts = hit.points;
            const n = pts.length / 2;
            for (let k = 0; k < n; k++) {
                const m = k + 1 === n ? 0 : k + 1;
                const x0 = pts[2 * k], y0 = pts[2 * k + 1], x1 = pts[2 * m], y1 = pts[2 * m + 1];
                const dx = x1 - x0, dy = y1 - y0;
                const len2 = dx * dx + dy * dy;
                if (!(len2 > 0)) continue;
                const t = Math.max(0, Math.min(1, ((x - x0) * dx + (y - y0) * dy) / len2));
                const d2 = (x - (x0 + t * dx)) ** 2 + (y - (y0 + t * dy)) ** 2;
                if (d2 < bestDist2) {
                    bestDist2 = d2;
                    best = { x0, y0, x1, y1 };
                }
            }
        }
        return best;
    }

    // Hover in Angle mode: at most one query in flight, and only the latest
    // position is asked about once it lands, so a fast pointer never queues up
    // a backlog of stale answers.
    let edgeHoverBusy = false;
    function hoverEdge(x, y) {
        edgeHoverAt = { x, y };
        if (edgeHoverBusy) return;
        edgeHoverBusy = true;
        const ask = edgeHoverAt;
        modulePromise.then(async (Module) => {
            try {
                const edge = await edgeAt(Module, ask.x, ask.y);
                if (currentMode !== "edges" || edgeHoverAt === null) return;
                if (edge) Module.setEdgeHover(true, edge.x0, edge.y0, edge.x1, edge.y1);
                else Module.setEdgeHover(false, 0, 0, 0, 0);
            } catch {
                // A failed hover says nothing; a click reports the failure.
            } finally {
                edgeHoverBusy = false;
                if (edgeHoverAt && edgeHoverAt !== ask && currentMode === "edges") {
                    hoverEdge(edgeHoverAt.x, edgeHoverAt.y);
                }
            }
        });
    }

    // While Select is Cell or Auto, the placement a click would select is
    // outlined as the pointer moves, with one query in flight at a time, as
    // hoverEdge does. Only once the layout's click index is ready: hovering
    // never starts reading the layout, which on a large one is the slow part
    // the first click waits for.
    let placementHoverAt = null;
    let placementHoverBusy = false;
    function hoverPlacement(x, y) {
        placementHoverAt = { x, y };
        if (placementHoverBusy) return;
        const loaded = slots.filter((slot) => slot.loaded && slot.source);
        if (loaded.length === 0 || !loaded.every((slot) => slot.inspector && slot.inspector.settled)) return;
        placementHoverBusy = true;
        const ask = placementHoverAt;
        modulePromise.then(async (Module) => {
            try {
                const hits = await shapesAt(Module, ask.x, ask.y);
                if (placementHoverAt === null || pickLevel === "shape" || currentMode !== "pan") return;
                const target = targetsFor(hits, pickLevel)[0];
                if (target && target.level !== null) Module.setHoverBox(Array.from(target.hit.path[target.level].box));
                else Module.setHoverBox([]);
            } catch {
                // A failed hover says nothing; a click reports the failure.
            } finally {
                placementHoverBusy = false;
                if (placementHoverAt && placementHoverAt !== ask && pickLevel !== "shape" && currentMode === "pan") {
                    hoverPlacement(placementHoverAt.x, placementHoverAt.y);
                }
            }
        });
    }

    function clearHoverBox() {
        placementHoverAt = null;
        if (resolvedModule) resolvedModule.setHoverBox([]);
    }

    // A click in Angle mode: picks the edge under it as the first or second
    // of a pair. A click away from every edge does nothing.
    async function pickEdgeAt(x, y) {
        const Module = await modulePromise;
        const slow = setTimeout(() => showCopyToast("Reading the layout to find edges..."), 250);
        let edge;
        try {
            edge = await edgeAt(Module, x, y);
        } finally {
            clearTimeout(slow);
        }
        if (!edge || currentMode !== "edges") return;
        Module.pickEdge(edge.x0, edge.y0, edge.x1, edge.y1);
        refreshRulerRow(Module);
    }

    // Picks the `index`-th shape (wrapping) under a world point, outlines it
    // and shows the card. Resolves to its ShapeInfo, or null when there is
    // nothing there -- which clears the selection, the way clicking empty
    // space does.
    async function pickAt(x, y, index = 0, { up = false } = {}) {
        const generation = ++pickGeneration;
        const Module = await modulePromise;
        // The first click on a large layout waits for its index to be built;
        // say so rather than leaving the click looking ignored.
        const slow = setTimeout(() => {
            if (generation === pickGeneration) showCopyToast("Reading the layout to find shapes...");
        }, 250);
        let hits;
        try {
            hits = await shapesAt(Module, x, y);
        } finally {
            clearTimeout(slow);
        }
        if (generation !== pickGeneration) return selection;
        lastPick = { x, y, zoom: Module.getCamera().zoom };
        if (hits.length === 0) {
            applySelection(null);
            return null;
        }
        let targets = targetsFor(hits, pickLevel);
        if (up) {
            // One level above what a plain click there selects: the shape's
            // own placement, or the placement around the plain pick's.
            const plain = targets[0];
            const level = plain.level === null ? plain.hit.path.length - 1 : plain.level - 1;
            targets = level >= 1 ? [{ hit: plain.hit, level }] : [plain];
        }
        const at = ((index % targets.length) + targets.length) % targets.length;
        const info = describeTarget(Module, targets[at], at, targets.length);
        applySelection(info);
        return info;
    }

    function applySelection(info, { keepExtras = false } = {}) {
        if (!keepExtras || !info) extraSelections = [];
        const changed = selection !== info;
        selection = info;
        pushExtraSelections();
        updateSpotlight();
        followSelectionInHierarchy(info);
        markSchematicSelection(info);
        modulePromise.then((Module) => {
            if (selection !== info) return;
            if (!info) {
                Module.clearSelection();
            } else if (info.kind === "label") {
                Module.setLabelSelection(info.anchor.x, info.anchor.y, labelBoxes.get(info), slotOf(info.slot).index);
            } else {
                Module.setSelection(info.points, slotOf(info.slot).index);
            }
        });
        renderInspectCard();
        if (changed) hostElement.dispatchEvent(new CustomEvent("gds-select", { detail: info }));
    }

    // The extra selections' outlines, handed to the renderer as one batch.
    function pushExtraSelections() {
        const points = [], counts = [];
        for (const info of extraSelections) {
            if (info.kind === "label") {
                const { x, y } = info.anchor;
                points.push(x, y, x, y);
                counts.push(2);
                continue;
            }
            points.push(...info.points);
            counts.push(info.points.length / 2);
        }
        modulePromise.then((Module) => Module.setExtraSelections(points, counts));
    }

    // The spotlight's boxes: every selected shape's or placement's box, or
    // none while it is off. A label has no size in the layout to light.
    function updateSpotlight() {
        const lit = actions.spotlight && selection ? [...extraSelections, selection] : [];
        const boxes = [];
        for (const info of lit) {
            if (info.kind === "label") continue;
            boxes.push(info.bbox.minX, info.bbox.minY, info.bbox.maxX, info.bbox.maxY);
        }
        modulePromise.then((Module) => Module.setSpotlight(boxes));
    }

    // What makes two selections the same one, for Shift+click to take a
    // selected thing back out.
    function selectionKey(info) {
        if (info.kind === "instance") {
            const hit = selectionHits.get(info);
            return hit ? `i:${placementKey(hit, info.level)}` : `i:${info.slot}|${info.pathText}`;
        }
        if (info.kind === "label") return `l:${info.slot}|${info.text}|${info.anchor.x},${info.anchor.y}`;
        return `p:${info.slot}|${info.layer}/${info.datatype}|${info.pathText}|${info.points.join(",")}`;
    }

    // Shift+click: adds what a click there would select to the selection,
    // or takes it out when it is already in it.
    async function toggleAt(x, y) {
        const generation = ++pickGeneration;
        const Module = await modulePromise;
        const hits = await shapesAt(Module, x, y);
        if (generation !== pickGeneration) return;
        const targets = targetsFor(hits, pickLevel);
        if (targets.length === 0) return;
        lastPick = { x, y, zoom: Module.getCamera().zoom };
        const info = describeTarget(Module, targets[0], 0, targets.length);
        const key = selectionKey(info);
        const all = selection ? [...extraSelections, selection] : [...extraSelections];
        const at = all.findIndex((other) => selectionKey(other) === key);
        if (at >= 0) {
            all.splice(at, 1);
            const latest = all.pop() || null;
            extraSelections = all;
            applySelection(latest, { keepExtras: true });
        } else {
            extraSelections = all;
            applySelection(info, { keepExtras: true });
        }
    }

    function clearShapeSelection() {
        pickGeneration++;
        lastPick = null;
        if (selection) applySelection(null);
    }

    // The card's text, line by line: what Copy puts on the clipboard, and
    // the rows the card shows.
    function inspectLines(info) {
        const d = unitDecimals(info.unit);
        const um = (v) => fmtUm(v, d);
        if (info.kind === "instance") {
            const step = info.path[info.path.length - 1];
            const title = info.instanceName || (step.placement ? `${info.cell} ${step.placement}` : info.cell);
            const lines = [["Instance", title], ["Cell", info.cell], ["Path", info.pathText]];
            if (comparing()) {
                const slot = slotOf(info.slot);
                lines.push(["Layout", `${slot.id.toUpperCase()}${slot.name ? ` (${slot.name})` : ""}`]);
            }
            lines.push(
                ["Bounding box", `(${um(info.bbox.minX)}, ${um(info.bbox.minY)})–(${um(info.bbox.maxX)}, ` +
                                 `${um(info.bbox.maxY)}) µm`],
                ["Size", `${um(info.width)} × ${um(info.height)} µm`]
            );
            return lines;
        }
        const name = info.layerName ? ` ${info.layerName}` : "";
        const lines = [["Layer", `${info.layer}/${info.datatype}${name}`]];
        if (info.kind === "label") lines.push(["Text", info.text]);
        lines.push(["Cell", info.cell], ["Path", info.pathText]);
        if (comparing()) {
            const slot = slotOf(info.slot);
            lines.push(["Layout", `${slot.id.toUpperCase()}${slot.name ? ` (${slot.name})` : ""}`]);
        }
        if (info.kind === "label") {
            lines.push(["Anchor", `(${um(info.anchor.x)}, ${um(info.anchor.y)}) µm`]);
            if (info.rotation !== 0) lines.push(["Rotation", `${Number(info.rotation.toFixed(6))}°`]);
            if (info.magnification !== 1) lines.push(["Magnification", String(Number(info.magnification.toFixed(6)))]);
            return lines;
        }
        lines.push(
            ["Bounding box", `(${um(info.bbox.minX)}, ${um(info.bbox.minY)})–(${um(info.bbox.maxX)}, ` +
                             `${um(info.bbox.maxY)}) µm`],
            ["Size", `${um(info.width)} × ${um(info.height)} µm`],
            ["Area", `${fmtUm(info.area, Math.min(9, 2 * d))} µm²`],
            ["Perimeter", `${um(info.perimeter)} µm`],
            ["Vertices", String(info.vertexCount)]
        );
        return lines;
    }

    // "TOP > RING_MOD #2 > RING", with the last step -- the cell whose own
    // geometry holds the shape -- drawn as a tag. With `short`, only that
    // last step, after "… >" when there are steps above it. Details shows
    // the whole path; the card shows the short one until it is clicked.
    //
    // With `pick`, each placement on the path (every step below the top
    // cell) is a button that selects that placement: pick(i) is called with
    // its step index. The selected instance's own step is not one.
    function pathWithOwner(info, short = false, pick = null) {
        const out = document.createDocumentFragment();
        const last = info.path.length - 1;
        const isInstance = info.kind === "instance";
        if (short && last > 0) out.append("… > ");
        info.path.forEach((step, i) => {
            if (short && i < last) return;
            if (i > 0 && !(short && i === last)) out.append(" > ");
            const text = step.placement ? `${step.cell} ${step.placement}` : step.cell;
            if (pick && i > 0 && !(isInstance && i === last)) {
                const button = document.createElement("button");
                button.type = "button";
                button.className = i === last ? "path-step owner-cell" : "path-step";
                button.textContent = text;
                button.title = `Select this placement of ${step.cell}`;
                button.addEventListener("click", (event) => {
                    event.stopPropagation();
                    pick(i);
                });
                out.append(button);
                return;
            }
            if (i === last) {
                const owner = document.createElement("span");
                owner.className = "owner-cell";
                owner.textContent = step.cell;
                owner.title = isInstance ? "The selected instance's cell"
                    : `The cell that holds this ${info.kind === "label" ? "label" : "shape"}`;
                out.append(owner);
                if (step.placement) out.append(` ${step.placement}`);
            } else {
                out.append(text);
            }
        });
        return out;
    }

    // Whether the card shows the whole path to the cell. Kept from one
    // selection to the next.
    let cardFullPath = false;

    // The card's Cell row: the cell alone, or, once clicked, the whole path
    // down to it. A shape in the top cell has no path to show.
    //
    // Opened, each placement on the path is a button that selects it (see
    // pathWithOwner), and a separate button closes the path again: buttons
    // cannot nest, so the open path is not itself the toggle.
    function cardCellValue(td, info) {
        if (info.path.length < 2) {
            td.append(pathWithOwner(info));
            return;
        }
        const pick = (i) => selectLevel(info, i);
        const fill = () => {
            td.replaceChildren();
            if (cardFullPath) {
                const less = document.createElement("button");
                less.type = "button";
                // Drawn by CSS (::before), so the row's text stays the path
                // alone for anything that reads or copies it.
                less.className = "path-toggle path-less";
                less.title = "Show only the cell";
                less.setAttribute("aria-label", "Show only the cell");
                less.setAttribute("aria-expanded", "true");
                less.addEventListener("click", toggle);
                td.append(pathWithOwner(info, false, pick), less);
                return;
            }
            const button = document.createElement("button");
            button.type = "button";
            button.className = "path-toggle";
            button.append(pathWithOwner(info, true));
            button.title = "Show the full path; each placement on it can be selected";
            button.setAttribute("aria-expanded", "false");
            button.addEventListener("click", toggle);
            td.append(button);
        };
        function toggle() {
            cardFullPath = !cardFullPath;
            fill();
            placeInspectCard(info);
        }
        fill();
    }

    function renderInspectCard() {
        if (!inspectCardEl) return;
        const info = selection;
        inspectCardEl.classList.toggle("hidden", !info);
        if (!info) return;
        const lines = inspectLines(info);
        const isInstance = info.kind === "instance";
        els.inspectTitle.textContent = lines[0][1];
        // An instance holds many layers: no single layer's swatch.
        els.inspectSwatch.style.background = isInstance ? "transparent" : info.fillColor || "transparent";
        els.inspectSwatch.style.borderColor = isInstance ? "currentColor" : info.color || "currentColor";
        const body = els.inspectTable.tBodies[0];
        body.replaceChildren();
        for (const [label, value] of lines.slice(1)) {
            // The Cell row opens into the path (see cardCellValue); Copy
            // keeps both rows.
            if (label === "Path") continue;
            const tr = document.createElement("tr");
            const th = document.createElement("th");
            th.textContent = label;
            const td = document.createElement("td");
            if (label === "Layout") {
                // The same A/B badge the panel marks each layout's rows with.
                const chip = document.createElement("span");
                chip.className = `slot-chip slot-chip-${info.slot}`;
                chip.textContent = info.slot.toUpperCase();
                td.append(chip, " ", slotOf(info.slot).name || "");
            } else if (label === "Cell") {
                cardCellValue(td, info);
            } else {
                td.textContent = value;
                // A label's text as it is: its spaces kept, wrapped when long.
                if (label === "Text") td.className = "inspect-text";
            }
            tr.append(th, td);
            body.append(tr);
        }
        // Already the top cell, alone: there is nothing to switch to.
        const owner = slotOf(info.slot);
        els.inspectTop.disabled = owner.root === info.cell ||
            (owner.root === null && owner.topCells.length === 1 && owner.topCells[0] === info.cell);
        const isLabel = info.kind === "label";
        const noun = isInstance ? "instance" : isLabel ? "label" : "shape";
        els.inspectTop.title = isInstance ? "Draw this instance's cell as the top cell"
            : `Draw the cell that holds this ${noun} as the top cell`;
        els.inspectFrame.title = isLabel ? "Center the view on this label" : `Zoom the view to this ${noun}`;
        renderCardProperties(info);
        const Noun = noun[0].toUpperCase() + noun.slice(1);
        const status = [];
        if (info.count > 1) status.push(`${Noun} ${info.index + 1} of ${info.count} here. Click again for the next one.`);
        if (extraSelections.length > 0) {
            status.push(`${extraSelections.length + 1} selected. Shift+click adds or removes one.`);
        }
        els.inspectStatus.textContent = status.join(" ");
        placeInspectCard(info);
    }

    // How many properties the card lists before pointing at Details.
    const CARD_PROPERTY_ROWS = 4;

    function renderCardProperties(info) {
        const propsEl = els.inspectProps;
        if (!propsEl) return;
        const list = propertyRows(info.properties);
        propsEl.classList.toggle("hidden", list.length === 0);
        const body = propsEl.querySelector("tbody");
        body.replaceChildren();
        if (list.length === 0) return;
        els.inspectPropsHeading.textContent = `Properties (${list.length})`;
        for (const { key, value, line, binary } of list.slice(0, CARD_PROPERTY_ROWS)) {
            const tr = document.createElement("tr");
            const th = document.createElement("th");
            th.textContent = key;
            th.title = key;
            const td = document.createElement("td");
            td.textContent = line;
            // The whole value on hover, up to a screenful.
            td.title = value.length > 2000 ? `${value.slice(0, 2000)}...` : value;
            if (binary) td.classList.add("prop-binary");
            tr.append(th, td);
            body.append(tr);
        }
        if (list.length > CARD_PROPERTY_ROWS) {
            const tr = document.createElement("tr");
            const td = document.createElement("td");
            td.colSpan = 2;
            td.className = "prop-more";
            const more = document.createElement("button");
            more.type = "button";
            more.className = "prop-more-link";
            more.textContent = `${list.length - CARD_PROPERTY_ROWS} more in Details`;
            more.addEventListener("click", openShapeDetails);
            td.append(more);
            tr.append(td);
            body.append(tr);
        }
    }

    // Puts the card in whichever free corner of the canvas keeps it off the
    // shape: bottom left first, then top left, then the middle of either
    // edge. The right side is taken by the control panel and the readouts.
    function placeInspectCard(info) {
        const camera = resolvedModule ? resolvedModule.getCamera() : null;
        const width = glCanvas.clientWidth, height = glCanvas.clientHeight;
        const cardW = inspectCardEl.offsetWidth, cardH = inspectCardEl.offsetHeight;
        const margin = 8;
        const hierarchyOpen = hierarchyPanel && !hierarchyPanel.classList.contains("hidden");
        const left = margin + (hierarchyOpen ? hierarchyPanel.offsetWidth : 0);
        const bottom = height - cardH - 36;
        const center = Math.max(left, (width - cardW) / 2);
        const spots = [[left, bottom], [left, margin], [center, bottom], [center, margin]];
        let shape = null;
        if (camera) {
            const toScreen = (x, y) => [width / 2 + (x - camera.panX) * camera.zoom,
                                        height / 2 - (y - camera.panY) * camera.zoom];
            const [x0, y1] = toScreen(info.bbox.minX, info.bbox.minY);
            const [x1, y0] = toScreen(info.bbox.maxX, info.bbox.maxY);
            shape = { x0, y0, x1, y1 };
            // A label covers its drawn text, whose size is in pixels.
            const box = labelBoxes.get(info);
            if (box) shape = { x0: x0 + box[0], y0: y0 - box[3], x1: x1 + box[2], y1: y1 - box[1] };
        }
        const overlap = ([x, y]) => {
            if (!shape) return 0;
            const w = Math.min(x + cardW, shape.x1) - Math.max(x, shape.x0);
            const h = Math.min(y + cardH, shape.y1) - Math.max(y, shape.y0);
            return w > 0 && h > 0 ? w * h : 0;
        };
        let best = spots[0];
        let bestOverlap = Infinity;
        for (const spot of spots) {
            const covered = overlap(spot);
            if (covered < bestOverlap) {
                best = spot;
                bestOverlap = covered;
            }
            if (covered === 0) break;
        }
        inspectCardEl.style.left = `${Math.max(margin, best[0])}px`;
        inspectCardEl.style.top = `${Math.max(margin, best[1])}px`;
    }

    function copySelection() {
        if (!selection) return;
        const lines = inspectLines(selection);
        for (const { key, value } of propertyRows(selection.properties)) {
            lines.push([`Property ${key}`, value]);
        }
        const text = lines.map(([label, value]) => `${label}: ${value}`).join("\n");
        const what = selection.kind === "label" ? "label" : selection.kind === "instance" ? "instance" : "shape";
        copyText(text).then(
            () => showCopyToast(`Copied the ${what}'s details`),
            (err) => {
                // Blocked in some sandboxed webviews, as for Copy coordinate.
                // The card's text can still be selected and copied by hand.
                fail(`[GDS] clipboard write failed for the ${what} details:`, err);
                showCopyToast("Couldn't copy: select the card's text instead");
            }
        );
        return text;
    }

    if (inspectCardEl) {
        els.inspectClose?.addEventListener("click", clearShapeSelection);
        els.inspectCopy?.addEventListener("click", copySelection);
        els.inspectDetails?.addEventListener("click", openShapeDetails);
        els.inspectFrame?.addEventListener("click", () => {
            if (!selection) return;
            // A label has no size in the layout to zoom to, so it is centered
            // at the current zoom, as a label search's hit is.
            if (selection.kind === "label") {
                const { x, y } = selection.anchor;
                modulePromise.then((Module) => Module.goToPoint(x, y));
                return;
            }
            const { minX, minY, maxX, maxY } = selection.bbox;
            modulePromise.then((Module) => Module.zoomToBox(minX, minY, maxX, maxY));
        });
        els.inspectTop?.addEventListener("click", () => {
            if (!selection) return;
            setTopCell(selection.cell, selection.slot).catch((err) => {
                if (err && err.name !== "AbortError") fail("[GDS] top cell switch failed:", err);
            });
        });
    }

    // Clicks, told apart from drags by distance: renderer.cpp pans on every
    // mouse move while a button is down, so a press that travelled further
    // than CLICK_SLOP_PX was a pan and selects nothing. Pointer events rather
    // than mouse events so a tap selects too; a second finger cancels it,
    // since that is a pinch.
    if (glCanvas) {
        let press = null;
        let pointersDown = 0;
        glCanvas.addEventListener("pointerdown", (event) => {
            pointersDown++;
            press = null;
            if (pointersDown > 1 || event.button !== 0 || currentMode === "measure" || !resolvedModule) return;
            press = { id: event.pointerId, x: event.clientX, y: event.clientY, moved: false };
        }, { signal: disposeSignal });
        glCanvas.addEventListener("pointermove", (event) => {
            if (press && event.pointerId === press.id &&
                Math.hypot(event.clientX - press.x, event.clientY - press.y) > CLICK_SLOP_PX) {
                press.moved = true;
            }
        }, { signal: disposeSignal });
        const release = (event) => {
            pointersDown = Math.max(0, pointersDown - 1);
            if (!press || event.pointerId !== press.id) return;
            const clicked = event.type === "pointerup" && !press.moved &&
                Math.hypot(event.clientX - press.x, event.clientY - press.y) <= CLICK_SLOP_PX;
            press = null;
            if (!clicked || currentMode === "measure") return;
            const { x, y, camera } = canvasToWorld(event);
            if (currentMode === "edges") {
                pickEdgeAt(x, y).catch((err) => {
                    fail("[GDS] finding the clicked edge failed:", err);
                    showCopyToast(`Couldn't read this layout's edges: ${err.message || err}`);
                });
                return;
            }
            // The same spot again steps down to the next shape there. Compared
            // in screen pixels at an unchanged zoom, so a click that panned by a
            // pixel or two on the way still counts as the same spot.
            const again = selection && lastPick && lastPick.zoom === camera.zoom &&
                Math.hypot(x - lastPick.x, y - lastPick.y) * camera.zoom <= CLICK_SLOP_PX;
            if (event.shiftKey) {
                toggleAt(x, y).catch((err) => {
                    fail("[GDS] inspecting the clicked point failed:", err);
                    showCopyToast(`Couldn't inspect this layout: ${err.message || err}`);
                });
                return;
            }
            // Alt+click goes one level up: from the selection, when it is on
            // the same spot, else from what a plain click there would select.
            // (Ctrl+click is the macOS context menu, so it is not used.)
            if (event.altKey) {
                if (again) {
                    const hit = selectionHits.get(selection);
                    const current = selection.kind === "instance" ? selection.level : hit.path.length;
                    if (current - 1 >= 1) selectLevel(selection, current - 1);
                    else showCopyToast("Already the placement in the top cell");
                    return;
                }
                pickAt(x, y, 0, { up: true }).catch((err) => {
                    fail("[GDS] inspecting the clicked point failed:", err);
                    showCopyToast(`Couldn't inspect this layout: ${err.message || err}`);
                });
                return;
            }
            const pick = again ? pickAt(lastPick.x, lastPick.y, selection.index + 1) : pickAt(x, y, 0);
            pick.catch((err) => {
                fail("[GDS] inspecting the clicked point failed:", err);
                showCopyToast(`Couldn't inspect this layout: ${err.message || err}`);
            });
        };
        window.addEventListener("pointerup", release, { signal: disposeSignal });
        // Angle mode shows the edge a click would pick as the pointer moves.
        // No button down: a drag is a pan.
        glCanvas.addEventListener("pointermove", (event) => {
            if (currentMode !== "edges" || event.buttons !== 0 || !resolvedModule) return;
            const { x, y } = canvasToWorld(event);
            hoverEdge(x, y);
        }, { signal: disposeSignal });
        glCanvas.addEventListener("pointermove", (event) => {
            if (currentMode !== "pan" || pickLevel === "shape" || !resolvedModule) return;
            // A drag is a pan; the outline would only trail behind it.
            if (event.buttons !== 0) {
                clearHoverBox();
                return;
            }
            const { x, y } = canvasToWorld(event);
            hoverPlacement(x, y);
        }, { signal: disposeSignal });
        glCanvas.addEventListener("pointerleave", () => {
            if (pickLevel !== "shape") clearHoverBox();
            if (currentMode !== "edges" || !resolvedModule) return;
            edgeHoverAt = null;
            resolvedModule.setEdgeHover(false, 0, 0, 0, 0);
        }, { signal: disposeSignal });
        window.addEventListener("pointercancel", release, { signal: disposeSignal });
    }

    // Capture phase, because every lil-gui controller stopPropagation()s keydown
    // in the bubble phase -- a plain window listener would never hear [ / ]
    // while focus sits anywhere inside the panel, which is the normal state
    // after clicking any row (boolean rows are <label>s that focus their
    // checkbox; marker rows are <button>s that keep focus).
    window.addEventListener("keydown", (event) => {
        // With two viewers on the page both hear this, so only the one the
        // user last pointed at acts on it. A single viewer always owns the
        // keyboard, so this is a no-op in the common case.
        // The shortcuts dialog is modal: while it is up, Escape closes it and
        // does nothing else, and the viewer's other keys are left alone.
        // Checked before hasKeyboard, since a host can open it on a viewer
        // the user has not clicked.
        // The details dialog likewise; its filter box takes the typing.
        if (detailsOpen()) {
            if (event.key === "Escape") {
                event.preventDefault();
                event.stopPropagation();
                closeDetails();
            } else if (event.key === "Tab") {
                trapDetailsFocus(event);
            }
            return;
        }
        if (shortcutsOpen()) {
            if (event.key === "Escape") {
                event.preventDefault();
                event.stopPropagation();
                closeShortcuts();
            } else if (event.key === "Tab") {
                trapShortcutsFocus(event);
            }
            return;
        }
        if (!hasKeyboard()) return;
        // Don't hijack typing in lil-gui's text/number inputs -- but focused
        // checkboxes and buttons must not block marker stepping.
        // composedPath()[0], for the same retargeting reason as the canvas
        // menu's dismissal above: event.target here is the <gds-lens> host, so
        // this guard used to see "GDS-LENS" for every keystroke and let m/h//
        // through while someone was typing in a lil-gui text box.
        if (isTextEntry(event.composedPath()[0] || event.target)) return;
        // A host that lists its own shortcuts has bound H, /, M, [ and ]
        // itself and calls runAction for them, so the viewer leaves those keys
        // alone; acting on them here as well would run each action twice, or
        // run it on a key the user has since rebound to something else.
        if (!hostOwnsKeys && runKeyAction(event)) return;
        // Escape is the "put the canvas back" key: it takes down the things the
        // viewer draws on top of the layout at the user's request. For rulers that
        // is two steps rather than one (see escapeMeasure in renderer.cpp) -- the
        // first press abandons a measurement being placed, and only a press with
        // nothing left to abandon clears the finished ones and leaves the mode.
        // A finished measurement is an annotation, so it shouldn't disappear on the
        // same keystroke that backs out of a half-drawn one.
        if (event.key === "Escape") {
            // The canvas menu first and alone: it's the most recent thing put on
            // screen, and Escape shouldn't also throw away a measurement behind it.
            if (canvasMenuEl && !canvasMenuEl.classList.contains("hidden")) {
                hideCanvasMenu();
                return;
            }
            // With nothing else left for it to take down, Escape goes back from
            // a cell shown as the top to the file's own top cells.
            const selected = hierarchySelectedPath !== null || selection !== null;
            modulePromise.then((Module) => {
                const idle = currentMode === "pan" && annotationCount(Module) === 0 && !selected;
                if (!Module.escapeMeasure()) setMode("pan");
                refreshRulerRow(Module);
                if (idle) resetTopCells();
            });
            hierarchyDeselect();
            clearShapeSelection();
        }
    }, { capture: true, signal: disposeSignal });

    // The rebindable keys, for a host that has not taken them over. Returns
    // whether the key was one of them.
    function runKeyAction(event) {
        const action = {
            "[": "previousMarker",
            "]": "nextMarker",
            m: "toggleMeasure",
            M: "toggleMeasure",
            h: "toggleHierarchy",
            H: "toggleHierarchy",
            "/": "focusFind"
        }[event.key];
        if (!action) return false;
        // So the slash itself doesn't land in the find box that just took focus.
        if (action === "focusFind") event.preventDefault();
        runAction(action);
        return true;
    }

    // What the rebindable keys do, by name rather than by key, so a host that
    // binds the keys itself (see hostOwnsKeys) runs exactly the same code.
    function runAction(action) {
        switch (action) {
            // H shows/hides the hierarchy tree -- it's the one panel that takes a
            // slice of the viewport, so getting it out of the way is worth a key.
            case "toggleHierarchy": toggleHierarchy(); break;
            // "/" jumps to the find box (opening the panel if it's away), the way
            // it does in a file tree.
            case "focusFind": focusFindBox(); break;
            // Mode switching from the keyboard, since measuring is a two-hand job
            // (click, click, then back to panning): M enters distance mode, Escape
            // always lands back in pan mode and drops the ruler.
            case "toggleMeasure": setMode(currentMode === "measure" ? "pan" : "measure"); break;
            case "previousMarker": stepMarker(-1); break;
            case "nextMarker": stepMarker(1); break;
            case "showShortcuts": openShortcuts(); break;
            // Anything else is a newer host talking to an older viewer.
            default: break;
        }
    }

    // ---- Keyboard shortcuts dialog ----
    // Lists every key the viewer answers to. A host that implements
    // shortcuts() owns the rebindable ones, and its rows (asked for on every
    // opening, since the user can rebind between two) replace the built-in
    // list of them. The rows after those are the keys no host can rebind:
    // they act inside the viewer's own controls, or modify a mouse action.
    const hostOwnsKeys = hostCan("shortcuts");
    const BUILT_IN_SHORTCUTS = [
        { keys: "H", label: "Show or hide the cell hierarchy", action: "toggleHierarchy" },
        { keys: "/", label: "Find a cell or label", action: "focusFind" },
        { keys: "M", label: "Switch between Pan and Distance", action: "toggleMeasure" },
        { keys: "[", label: "Previous marker", action: "previousMarker" },
        { keys: "]", label: "Next marker", action: "nextMarker" }
    ];
    const FIXED_SHORTCUTS = [
        { keys: "Esc", label: "Close a menu, cancel a ruler or edge pair being placed, then clear the measurements and the selection" },
        { keys: "Up / Down", label: "In Find: move through the results" },
        { keys: "Enter", label: "In Find: go to the highlighted result" },
        { keys: "Alt", label: "While measuring: place a point without snapping" },
        { keys: "Shift", label: "While measuring: keep the ruler horizontal or vertical" },
        { keys: "Click", label: "Select the shape (or, with Select on Cell or Auto, the placement) under the pointer; click again for the one below it" },
        { keys: "Alt+Click", label: "Select one level up: the placement that holds what is selected" },
        { keys: "Shift+Click", label: "Add to the selection, or take out what is already in it" },
        { keys: "Drag", label: "Pan the view" },
        { keys: "Scroll", label: "Zoom the view" }
    ];
    const shortcutsOverlay = els.shortcutsOverlay;
    const shortcutsDialog = els.shortcutsDialog;
    const shortcutsBody = els.shortcutsTable && els.shortcutsTable.tBodies[0];
    // Where focus was before the dialog took it, to hand it back on close.
    let shortcutsReturnFocus = null;
    // Bumped on every opening and closing, so a host's rows that arrive after
    // the dialog was closed (or opened again) are dropped.
    let shortcutsGeneration = 0;

    const shortcutsOpen = () => !!shortcutsOverlay && !shortcutsOverlay.classList.contains("hidden");

    // "Ctrl+K D" as <kbd>Ctrl</kbd>+<kbd>K</kbd> <kbd>D</kbd>: chords split on
    // spaces, combinations on "+", alternatives on " / ". The "+" split needs
    // a character after it, so a key that is itself "+" survives.
    function renderKeys(cell, keys) {
        String(keys).split(" / ").forEach((alternative, i) => {
            if (i > 0) cell.append(" / ");
            alternative.split(" ").filter(Boolean).forEach((chord, j) => {
                if (j > 0) cell.append(" ");
                chord.split(/\+(?=.)/).forEach((key, k) => {
                    if (k > 0) cell.append("+");
                    const kbd = document.createElement("kbd");
                    kbd.textContent = key;
                    cell.append(kbd);
                });
            });
        });
    }

    function renderShortcuts(rows) {
        if (!shortcutsBody) return;
        shortcutsBody.replaceChildren();
        const valid = (Array.isArray(rows) ? rows : [])
            .filter((row) => row && typeof row.label === "string" && typeof row.keys === "string");
        valid.concat(FIXED_SHORTCUTS).forEach((row, i) => {
            const tr = document.createElement("tr");
            if (i === valid.length && i > 0) tr.className = "shortcut-fixed-first";
            const keys = document.createElement("td");
            keys.className = "shortcut-keys";
            renderKeys(keys, row.keys);
            const label = document.createElement("td");
            label.className = "shortcut-label";
            label.textContent = row.label;
            tr.append(keys, label);
            shortcutsBody.append(tr);
        });
    }

    function openShortcuts() {
        if (!shortcutsOverlay) return;
        const generation = ++shortcutsGeneration;
        if (!shortcutsOpen()) {
            // The deepest focused element: the viewer's own controls are in
            // its shadow root, where document.activeElement only sees the host.
            shortcutsReturnFocus = deepActiveElement();
        }
        if (hostOwnsKeys) {
            // The fixed rows straight away, the host's when they arrive.
            renderShortcuts([]);
            askHostShortcuts().then((rows) => {
                if (generation === shortcutsGeneration) renderShortcuts(rows);
            });
        } else {
            renderShortcuts(BUILT_IN_SHORTCUTS);
        }
        if (els.shortcutsFooter) els.shortcutsFooter.classList.toggle("hidden", !hostCan("customizeShortcuts"));
        hideCanvasMenu();
        shortcutsOverlay.classList.remove("hidden");
        shortcutsDialog.focus();
    }

    // The host's rows, which also say what the tooltips that name a key
    // should name (see applyKeyHints). Every asking refreshes those, since the
    // user can rebind between two. Resolves to [] if the host's call fails.
    function askHostShortcuts() {
        return Promise.resolve()
            .then(() => host.shortcuts())
            .then((rows) => {
                applyKeyHints(rows);
                return rows;
            }, (err) => {
                fail("[GDS] the host's shortcuts() failed:", err);
                return [];
            });
    }

    // Tooltips that name a key, such as the hierarchy's "(H)", take that key
    // from the shortcut rows rather than having it written in: a host that
    // owns the keys may have bound the action to something else, or to
    // nothing. A row says which action it is through its `action`; a control
    // whose action no row names drops the hint rather than naming a key that
    // does not do it. See data-key-action in viewer-shell.html.
    function applyKeyHints(rows) {
        const keyFor = new Map();
        for (const row of Array.isArray(rows) ? rows : []) {
            if (row && typeof row.action === "string" && typeof row.keys === "string" && !keyFor.has(row.action)) {
                keyFor.set(row.action, row.keys);
            }
        }
        for (const el of viewerRoot.querySelectorAll("[data-key-action]")) {
            const key = keyFor.get(el.dataset.keyAction);
            el.title = el.dataset.title + (key ? (el.dataset.keyHint || " ({key})").replace("{key}", key) : "");
        }
    }

    // Until a host that owns the keys answers, no hint is better than the
    // default host's, which may well be wrong.
    if (hostOwnsKeys) {
        applyKeyHints([]);
        askHostShortcuts();
    } else {
        applyKeyHints(BUILT_IN_SHORTCUTS);
    }

    // For a host whose bindings change after mount: asks shortcuts() again,
    // and redraws the dialog if it is up.
    function refreshShortcuts() {
        if (!hostOwnsKeys) return;
        const generation = shortcutsGeneration;
        askHostShortcuts().then((rows) => {
            if (shortcutsOpen() && generation === shortcutsGeneration) renderShortcuts(rows);
        });
    }

    function closeShortcuts() {
        if (!shortcutsOpen()) return;
        shortcutsGeneration++;
        shortcutsOverlay.classList.add("hidden");
        const target = shortcutsReturnFocus;
        shortcutsReturnFocus = null;
        if (target && target.isConnected && target !== document.body && typeof target.focus === "function") {
            target.focus();
        } else {
            // Nothing to go back to: don't leave focus on a hidden dialog.
            shortcutsDialog.blur();
        }
    }

    // Keeps Tab inside the dialog while it is up, as aria-modal promises.
    function trapShortcutsFocus(event) {
        const focusable = [...shortcutsDialog.querySelectorAll("button")]
            .filter((el) => el.offsetParent !== null);
        if (focusable.length === 0) return;
        const first = focusable[0];
        const last = focusable[focusable.length - 1];
        const current = viewerRoot.activeElement;
        if (event.shiftKey && (current === first || current === shortcutsDialog)) {
            event.preventDefault();
            last.focus();
        } else if (!event.shiftKey && current === last) {
            event.preventDefault();
            first.focus();
        }
    }

    if (shortcutsOverlay) {
        els.shortcutsClose?.addEventListener("click", closeShortcuts);
        els.shortcutsCustomize?.addEventListener("click", () => {
            closeShortcuts();
            hostCall("customizeShortcuts");
        });
        // A click on the dimmed area around the dialog, not inside it.
        shortcutsOverlay.addEventListener("click", (event) => {
            if (event.target === shortcutsOverlay) closeShortcuts();
        });
    }

    // ---- Details dialog ----
    // Everything the viewer knows about a shape, a cell or a library, with
    // every property whole. The card and the hierarchy panel only have room
    // for a summary; this is where a 400-character value or a cell with sixty
    // properties is read. Modal, like the shortcuts dialog.
    //
    // A section is { heading, rows?, properties?, groups?, note? }: `rows` are
    // [label, value] pairs, `properties` a property list (an empty one says
    // so), and `groups` a list of { label, properties } shown under it.
    const detailsOverlay = els.detailsOverlay;
    const detailsDialog = els.detailsDialog;
    let detailsReturnFocus = null;
    let detailsSections = [];
    // With more property rows than this, the dialog offers a filter.
    const DETAILS_FILTER_FROM = 10;

    const detailsOpen = () => !!detailsOverlay && !detailsOverlay.classList.contains("hidden");

    function detailsTable(rows, isProperty) {
        const table = document.createElement("table");
        table.className = "details-table";
        const body = document.createElement("tbody");
        for (const row of isProperty ? propertyRows(rows) : rows) {
            const tr = document.createElement("tr");
            const th = document.createElement("th");
            const td = document.createElement("td");
            if (isProperty) {
                const { key, value, binary } = row;
                th.textContent = key;
                td.textContent = value;
                if (binary) {
                    const badge = document.createElement("span");
                    badge.className = "details-badge";
                    badge.textContent = "not text";
                    badge.title = "Bytes that are not text are shown as \\xNN";
                    td.append(badge);
                }
                tr.dataset.filterText = `${key}\n${value}`.toLowerCase();
            } else {
                th.textContent = row[0];
                // A row may draw its value itself; row[1] stays the text
                // Copy all uses.
                if (typeof row[2] === "function") td.append(row[2]());
                else td.textContent = row[1];
            }
            tr.append(th, td);
            body.append(tr);
        }
        table.append(body);
        return table;
    }

    function detailsNote(text) {
        const note = document.createElement("div");
        note.className = "details-note";
        note.textContent = text;
        return note;
    }

    function renderDetailsSection(section) {
        const block = document.createElement("div");
        block.className = "details-section";
        const heading = document.createElement("div");
        heading.className = "details-heading";
        heading.textContent = section.heading;
        block.append(heading);
        if (section.rows && section.rows.length) block.append(detailsTable(section.rows, false));
        if (section.properties) {
            block.append(section.properties.length
                ? detailsTable(section.properties, true)
                : detailsNote("No properties"));
        }
        for (const group of section.groups || []) {
            const sub = document.createElement("div");
            sub.className = "details-subheading";
            sub.textContent = group.label;
            block.append(sub);
            block.append(group.properties && group.properties.length
                ? detailsTable(group.properties, true)
                : detailsNote("No properties"));
        }
        if (section.note) block.append(detailsNote(section.note));
        return block;
    }

    function countPropertyRows(sections) {
        let n = 0;
        for (const section of sections) {
            n += propertyRows(section.properties).length;
            for (const group of section.groups || []) n += propertyRows(group.properties).length;
        }
        return n;
    }

    function openDetails(title, sections) {
        if (!detailsOverlay) return;
        if (!detailsOpen()) detailsReturnFocus = deepActiveElement();
        detailsSections = sections;
        els.detailsTitle.textContent = title;
        els.detailsTitle.title = title;
        els.detailsBody.replaceChildren(...sections.map(renderDetailsSection));
        const filterable = countPropertyRows(sections) > DETAILS_FILTER_FROM;
        els.detailsFilterRow.classList.toggle("hidden", !filterable);
        els.detailsFilter.value = "";
        els.detailsFilterNote.textContent = "";
        hideCanvasMenu();
        detailsOverlay.classList.remove("hidden");
        els.detailsBody.scrollTop = 0;
        if (filterable) els.detailsFilter.focus();
        else detailsDialog.focus();
    }

    function closeDetails() {
        if (!detailsOpen()) return;
        detailsOverlay.classList.add("hidden");
        els.detailsBody.replaceChildren();
        detailsSections = [];
        const target = detailsReturnFocus;
        detailsReturnFocus = null;
        if (target && target.isConnected && target !== document.body && typeof target.focus === "function") {
            target.focus();
        } else {
            detailsDialog.blur();
        }
    }

    function filterDetails() {
        const query = els.detailsFilter.value.trim().toLowerCase();
        let shown = 0, total = 0;
        for (const tr of els.detailsBody.querySelectorAll("tr[data-filter-text]")) {
            total++;
            const match = !query || tr.dataset.filterText.includes(query);
            tr.classList.toggle("filtered-out", !match);
            if (match) shown++;
        }
        els.detailsFilterNote.textContent = query ? `${shown} of ${total} properties match` : "";
    }

    // The dialog as plain text, for Copy all: what it shows, filter aside.
    function detailsText() {
        const lines = [els.detailsTitle.textContent];
        for (const section of detailsSections) {
            lines.push("", `== ${section.heading} ==`);
            for (const [label, value] of section.rows || []) lines.push(`${label}: ${value}`);
            const props = (list) => {
                if (!list || list.length === 0) {
                    lines.push("(no properties)");
                    return;
                }
                for (const { key, value } of propertyRows(list)) {
                    lines.push(`${key}: ${value}`);
                }
            };
            if (section.properties) props(section.properties);
            for (const group of section.groups || []) {
                lines.push(`-- ${group.label} --`);
                props(group.properties);
            }
            if (section.note) lines.push(section.note);
        }
        return lines.join("\n");
    }

    // Keeps Tab inside the dialog while it is up.
    function trapDetailsFocus(event) {
        const focusable = [...detailsDialog.querySelectorAll("button, input")]
            .filter((el) => el.offsetParent !== null);
        if (focusable.length === 0) return;
        const first = focusable[0];
        const last = focusable[focusable.length - 1];
        const current = viewerRoot.activeElement;
        if (event.shiftKey && (current === first || current === detailsDialog)) {
            event.preventDefault();
            last.focus();
        } else if (!event.shiftKey && current === last) {
            event.preventDefault();
            first.focus();
        }
    }

    // The selected shape or label: the card's rows, its properties, and the
    // cell and reference properties at every step of the path to it -- which
    // instance it belongs to is often the thing being looked for.
    function openShapeDetails() {
        if (!selection) return;
        const info = selection;
        const isLabel = info.kind === "label";
        const sections = [
            // The path marks the owning cell, as on the card.
            { heading: isLabel ? "Label" : info.kind === "instance" ? "Instance" : "Shape",
              rows: inspectLines(info).slice(1)
                  .filter(([label]) => label !== "Cell")
                  .map((row) => (row[0] === "Path" ? [row[0], row[1], () => pathWithOwner(info)] : row)) },
            { heading: "Properties", properties: info.properties || [] }
        ];
        const steps = info.path.map((step, i) => ({ step, parent: i > 0 ? info.path[i - 1].cell : null }));
        const withProperties = steps.filter(({ step }) => step.cellProperties || step.referenceProperties);
        if (withProperties.length === 0) {
            sections.push({ heading: "Hierarchy", note: `No cell or reference properties along ${info.pathText}` });
        }
        for (const { step, parent } of withProperties) {
            const groups = [];
            if (step.cellProperties) groups.push({ label: "Cell", properties: step.cellProperties });
            if (step.referenceProperties) {
                groups.push({ label: `Reference${step.placement ? ` ${step.placement}` : ""} in ${parent}`,
                              properties: step.referenceProperties });
            }
            const heading = parent ? `${step.cell} (in ${parent})` : `${step.cell} (top)`;
            // Cell properties alone need no "Cell" label under the cell's own
            // heading; the label only tells them apart from the reference's.
            if (groups.length === 1 && !step.referenceProperties) {
                sections.push({ heading, properties: step.cellProperties });
            } else {
                sections.push({ heading, groups });
            }
        }
        openDetails(detailsTitleFor(info), sections);
    }


    // The card's title line, for the dialog's.
    function detailsTitleFor(info) {
        const title = inspectLines(info)[0][1];
        if (info.kind === "instance") return `Instance ${title}`;
        return info.kind === "label" ? `Label "${oneLine(info.text)}" on ${title}` : `Shape on ${title}`;
    }

    // A row of the hierarchy panel: the cell, how it is placed in the parent
    // the row sits under, its properties, and its ports.
    function openCellDetails(cell, node, depth, parentCell) {
        const rows = [["Name", cell.name]];
        if (comparing()) {
            const slot = slotOf(cell.slot);
            rows.push(["Layout", `${slot.id.toUpperCase()}${slot.name ? ` (${slot.name})` : ""}`]);
        }
        rows.push(["Own shapes", String(cell.polygons)], ["Labels", String(cell.labels)],
                  ["Child cells", String(cell.refs.length)]);
        if (cell.bbox) {
            const b = cell.bbox;
            rows.push(["Bounding box", `(${fmtCoord(b.minX)}, ${fmtCoord(b.minY)})–(${fmtCoord(b.maxX)}, ` +
                                       `${fmtCoord(b.maxY)}) µm, in its own frame`]);
        }
        if (depth > 0 && parentCell) rows.push(["Placements", `${node.count} in ${parentCell.name}`]);
        const sections = [
            { heading: "Cell", rows },
            { heading: "Cell properties", properties: parsePropertyJson(cell.properties) || [] }
        ];
        if (depth > 0 && parentCell) {
            const groups = (node.propertyGroups || []).map((group) => ({
                label: `${group.count} placement${group.count === 1 ? "" : "s"}`,
                properties: parsePropertyJson(group.properties) || []
            }));
            const section = { heading: `References in ${parentCell.name}`, groups };
            if (groups.length === 0) section.properties = [];
            if (node.ungroupedCount > 0) {
                section.note = `${node.ungroupedCount} more placements carry other lists, not shown`;
            }
            sections.push(section);
        }
        if (cell.ports && cell.ports.length > 0) {
            sections.push({
                heading: `Ports (${cell.ports.length})`,
                rows: cell.ports.map((p) => [p.name, `${p.type || "port"} at (${fmtCoord(p.x)}, ${fmtCoord(p.y)}) µm, ` +
                                             `${p.angle}°, width ${fmtCoord(p.width)} µm, layer ${p.layer}/${p.datatype}`])
            });
        }
        openDetails(`Cell ${cell.name}`, sections);
    }

    // Each loaded layout's library record.
    function openLibraryDetails() {
        const loaded = slots.filter((slot) => slot.loaded && slot.hierarchy);
        if (loaded.length === 0) return;
        const sections = [];
        for (const slot of loaded) {
            const library = slot.hierarchy.library || {};
            const rows = [["Library name", library.name || "(none)"]];
            if (slot.name) rows.push(["File", slot.name]);
            if (library.precision > 0) {
                // The reader rescales the user unit to 1 µm; the database
                // unit (the coordinate step) is the file's own.
                rows.push(["Database unit", `${Number((library.precision * 1e6).toPrecision(6))} µm`]);
            }
            rows.push(["Cells", String(slot.hierarchy.cellCount || 0)]);
            if (slot.topCells.length) rows.push(["Top cells", slot.topCells.join(", ")]);
            if (slot.hierarchy.kfactory) rows.push(["Ports", String(slot.hierarchy.portCount || 0)]);
            sections.push(
                { heading: comparing() ? `Layout ${slot.id.toUpperCase()}` : "Library", rows },
                { heading: "Library properties", properties: parsePropertyJson(library.properties) || [] });
        }
        openDetails(loaded.length > 1 ? "Libraries" : `Library ${loaded[0].hierarchy.library?.name || ""}`.trim(),
                    sections);
    }

    if (detailsOverlay) {
        els.detailsClose?.addEventListener("click", closeDetails);
        els.detailsFilter?.addEventListener("input", filterDetails);
        els.detailsCopy?.addEventListener("click", () => {
            copyText(detailsText()).then(
                () => showCopyToast("Copied the details"),
                (err) => {
                    fail("[GDS] clipboard write failed for the details:", err);
                    showCopyToast("Couldn't copy: select the text instead");
                });
        });
        detailsOverlay.addEventListener("click", (event) => {
            if (event.target === detailsOverlay) closeDetails();
        });
    }
    els.hierarchyInfo?.addEventListener("click", openLibraryDetails);

    // ---- Keyboard context ----
    // A host that binds single keys (H, M, /) needs to know when a keystroke
    // is meant for the viewer rather than for a text box, and it cannot see
    // into the shadow root to find out. setKeyboardContext(active) tells it:
    // true while this page has focus and that focus is not in a text field.
    // Called once at mount and then only on a change.
    let keyboardContext = null;

    function deepActiveElement() {
        let el = document.activeElement;
        while (el && el.shadowRoot && el.shadowRoot.activeElement) el = el.shadowRoot.activeElement;
        return el;
    }

    function reportKeyboardContext(focused) {
        if (!hostCan("setKeyboardContext")) return;
        const active = document.hasFocus() && !isTextEntry(focused);
        if (active === keyboardContext) return;
        keyboardContext = active;
        hostCall("setKeyboardContext", active);
    }

    // focusin and focusout are composed, so a listener on window hears focus
    // entering or leaving the viewer; composedPath()[0] is the element itself
    // rather than the <gds-lens> it is retargeted to. Focus moving between two
    // elements inside the shadow root never reaches window, though (both ends
    // retarget to the host, and an event whose target and relatedTarget are
    // the same node is not dispatched to it), so the shadow root gets the
    // same listeners. adopt() adds them to the new root after a move.
    function watchFocus(target) {
        if (!hostCan("setKeyboardContext")) return;
        target.addEventListener("focusin", (event) => {
            reportKeyboardContext(event.composedPath()[0]);
        }, { signal: disposeSignal });
        // A focusout with somewhere to go is followed by that element's
        // focusin, so only focus dropping to nothing is reported here.
        // Reporting both would flicker the context between two text fields.
        target.addEventListener("focusout", (event) => {
            if (!event.relatedTarget) reportKeyboardContext(null);
        }, { signal: disposeSignal });
    }

    if (hostCan("setKeyboardContext")) {
        watchFocus(window);
        watchFocus(viewerRoot);
        window.addEventListener("focus", (event) => {
            if (event.target === window) reportKeyboardContext(deepActiveElement());
        }, { signal: disposeSignal });
        window.addEventListener("blur", (event) => {
            if (event.target === window) reportKeyboardContext(null);
        }, { signal: disposeSignal });
        reportKeyboardContext(deepActiveElement());
    }

    // ---- "Newer version on disk" banner ----
    // A host that watches the layout file calls viewer.showStale() when it changes
    // underneath us; this is only the UI for that. Clicking Reload calls the host's
    // requestReload(), asking it to re-read and re-send the file -- the viewer
    // never touches disk itself, and hides this banner entirely for a host that
    // implements neither (see hostCan in the host block above).
    const staleBanner = els.staleBanner;
    const staleText = els.staleText;
    const staleReloadBtn = els.staleReloadBtn;
    const staleAlwaysBtn = els.staleAlwaysBtn;
    const staleDismiss = els.staleDismiss;

    function showStaleBanner(show, text) {
        if (!staleBanner) return;
        if (text) staleText.textContent = text;
        staleBanner.classList.toggle("hidden", !show);
    }

    if (staleReloadBtn) {
        staleReloadBtn.addEventListener("click", () => {
            showStaleBanner(false);
            hostCall("requestReload");
        });
    }
    if (staleAlwaysBtn) {
        // "Reload, and stop asking": writes through to the GDS-Lens.autoReload
        // setting so the choice sticks across viewers and restarts. One-way by
        // design -- the banner only exists while auto-reload is off, so there's
        // nothing here to turn it back off with; that's the "GDSLens: Toggle
        // Auto-Reload on Change" command (and the Settings UI).
        staleAlwaysBtn.addEventListener("click", () => {
            showStaleBanner(false);
            hostCall("setAutoReload", true);
            hostCall("requestReload");
        });
    }
    if (staleDismiss) {
        staleDismiss.addEventListener("click", () => showStaleBanner(false));
    }

    // State carried across a reload so re-reading the file doesn't reset the
    // user's working context. Captured just before the new geometry is uploaded
    // (uploadLayers re-frames the camera and rebuilds the layer table from the
    // new file), re-applied just after.
    function captureViewState(Module) {
        const layers = Module.getLayers();
        // Nothing drawn yet (reload triggered while the first load was still in
        // flight) -- there's no camera worth keeping, and restoring the default
        // zoom-1-at-origin would override the framing uploadLayers is about to do.
        if (layers.length === 0) return null;
        const visibility = {};
        for (const layer of layers) {
            visibility[`${layer.layer}/${layer.datatype}`] = layer.visible;
        }
        return { camera: Module.getCamera(), visibility: visibility };
    }

    function restoreViewState(Module, saved) {
        if (!saved) return;
        // Only layers that existed before are restored -- ones the edit newly
        // introduced keep the fresh load's default so they aren't invisible for
        // no discoverable reason.
        for (const layer of Module.getLayers()) {
            const wasVisible = saved.visibility[`${layer.layer}/${layer.datatype}`];
            if (wasVisible !== undefined && wasVisible !== layer.visible) {
                Module.setLayerVisible(layer.layer, layer.datatype, wasVisible);
            }
        }
        if (saved.camera) Module.setCamera(saved.camera.zoom, saved.camera.panX, saved.camera.panY);
    }

    // ---- Named views ----
    // A view is a camera plus which layers were on -- the two halves of "how I was
    // looking at this design" -- saved under a name and persisted by the host
    // (loadViews/saveViews on the ViewerHost; the default browser host puts them in
    // localStorage), so they're still there when the file is reopened days later.
    //
    // Deliberately not part of one: the render toggles (Fill / Text / Merge /
    // Grid). Those are a preference set once for how you like layouts drawn, not a
    // place in a design -- which is exactly the split the Display folder is built
    // around -- and a saved view that quietly flipped them back would undo a
    // setting the user didn't think they were saving.
    //
    // Restoring is the reload path's restore, reused as-is: keeping the camera and
    // the layer set across a re-read of the file is the same problem as putting
    // them back from a name, and captureViewState/restoreViewState already are it.
    // ---- Compare ----
    // Only built once a second layout is loaded, and taken down again when one
    // is unloaded: with a single layout every control in here is a no-op, and a
    // folder full of no-ops is worse than no folder.
    //
    // There is no "comparison mode" flag behind this. The viewer holds one or
    // two layouts; the panel grows the controls that mean something for two.
    let compareFolder = null;
    // blend: 0 shows only the first layout, 1 only the second, and the middle
    // overlays them. A plain crossfade rather than two independent opacity
    // sliders: the question being asked is "what is different between these
    // two", and the way you answer it is by moving between them, which one
    // control does and two make you coordinate.
    //
    // The object is what the lil-gui rows are bound to, and is therefore the
    // only copy of these values -- a second one alongside it would be a thing
    // to keep in step, which is the shape of bug this whole design exists to
    // stop having.
    const compareState = { blend: 0.5, tint: false, diff: false };
    let compareBlendRow = null;

    function applyBlend() {
        return modulePromise.then((Module) => {
            Module.setSlotAlpha(0, 1 - compareState.blend);
            Module.setSlotAlpha(1, compareState.blend);
        });
    }

    function setCompareBlend(value) {
        compareState.blend = Math.min(1, Math.max(0, Number(value) || 0));
        compareBlendRow?.updateDisplay();
        return applyBlend();
    }

    function renderCompareFolder() {
        if (compareFolder) {
            compareFolder.destroy();
            compareFolder = null;
            compareBlendRow = null;
        }
        if (!comparing()) {
            // Back to one layout: whatever the slider was left at must not keep
            // fading the only thing on screen.
            compareState.blend = 0.5;
            modulePromise.then((Module) => {
                Module.setSlotAlpha(0, 1);
                Module.setSlotAlpha(1, 1);
                Module.setDiffHighlight(false);
                Module.setSlotTint(false);
            });
            compareState.tint = false;
            compareState.diff = false;
            return;
        }

        compareFolder = gui.addFolder("Compare");
        compareFolder.open();

        // Which file is which, since every other control here says "A" and "B".
        for (const slot of slots) {
            const row = document.createElement("div");
            row.className = "lil-controller compare-file-row";
            const chip = slotChip(slot.id);
            chip.title = "";
            const name = document.createElement("span");
            name.className = "compare-file-name";
            name.textContent = slot.name || (slot.id === "a" ? "first layout" : "second layout");
            row.title = name.textContent;
            row.append(chip, name);
            compareFolder.$children.append(row);
        }

        compareBlendRow = compareFolder.add(compareState, "blend", 0, 1, 0.01).name("A ↔ B")
            .onChange((value) => setCompareBlend(value));
        compareBlendRow.domElement.title =
            "Crossfade between the two layouts: left shows only A, right only B, the middle overlays them";

        const tintRow = compareFolder.add(compareState, "tint").name("Tint sources")
            .onChange((on) => modulePromise.then((Module) => Module.setSlotTint(on)));
        tintRow.domElement.title =
            "Tint each layout toward its own hue. Off by default: it trades away the layer colors, " +
            "which is how layers are told apart";

        const diffRow = compareFolder.add(compareState, "diff").name("Highlight differences")
            .onChange((on) => modulePromise.then((Module) => Module.setDiffHighlight(on)));
        diffRow.domElement.title =
            "Mark where the two layouts disagree, per layer: red where only A has geometry, green where only B does. " +
            "Resolved at the zoom you are viewing -- zoom in to resolve smaller differences";

        applyBlend();
    }

    const viewsFolder = gui.addFolder("Views");
    viewsFolder.close();
    // Nothing loaded yet has no view to save, so the folder isn't there to be
    // opened until the first layout is drawn (see the gdsResult handler).
    viewsFolder.hide();

    // [{name, camera: {zoom, panX, panY}, visibility: {"1/0": true, ...}}], in the
    // order they were saved. The host holds the copy that outlives the session; this
    // is the working one.
    let namedViews = [];
    // The rows built for them, kept so a re-render can take exactly those down and
    // leave the Save row (which isn't one of them) alone.
    let viewControllers = [];
    // The state captured when the name was asked for. A view should be the view you
    // were looking at when you hit save, not wherever the camera ended up while the
    // input box was open.
    let pendingViewCapture = null;

    const saveViewController = viewsFolder.add({ save: () => requestSaveView() }, "save")
        .name("Save Current View");
    saveViewController.domElement.title =
        "Name the current camera and layer visibility, and keep it with this layout";

    function persistNamedViews() {
        // The viewer goes along because a host serving more than one has no
        // other way to tell them apart -- and one bucket shared by every viewer
        // on the page is a set that whichever saved last overwrites.
        hostCall("saveViews", namedViews, viewer);
    }

    // The name is asked for by the extension host rather than in the page: a
    // webview has no prompt() to call, and the host's input box validates as you
    // type and looks like the rest of the editor.
    function requestSaveView() {
        modulePromise.then((Module) => {
            const captured = captureViewState(Module);
            // Null means nothing is drawn yet -- there's no camera worth naming.
            if (!captured) return;
            pendingViewCapture = captured;
            Promise.resolve(hostCall("promptViewName", namedViews.map((view) => view.name)))
                .then((name) => {
                    if (name) saveNamedView(name);
                    else pendingViewCapture = null;
                });
        });
    }

    // Saves under the name the host came back with. A name already in the list
    // replaces that view in place rather than adding a second one under it: "save
    // as Overview again" means the overview moved.
    function saveNamedView(name) {
        const captured = pendingViewCapture;
        pendingViewCapture = null;
        if (!captured || !name) return;
        // The camera is copied field by field rather than passed along: what
        // getCamera() handed back crosses to the host and into stored state from
        // here, and this is the shape that has to keep working when it's read back
        // by a later version (see setNamedViews).
        const view = {
            name: name,
            camera: {
                zoom: captured.camera.zoom,
                panX: captured.camera.panX,
                panY: captured.camera.panY
            },
            visibility: captured.visibility
        };
        const at = namedViews.findIndex((existing) => existing.name.toLowerCase() === name.toLowerCase());
        if (at >= 0) namedViews[at] = view;
        else namedViews.push(view);
        renderNamedViews();
        persistNamedViews();
    }

    function deleteNamedView(view) {
        namedViews = namedViews.filter((existing) => existing !== view);
        renderNamedViews();
        persistNamedViews();
    }

    function restoreNamedView(view) {
        modulePromise.then((Module) => {
            // The solo snapshot describes the visibility set this is replacing, so
            // it would restore to a state that no longer exists.
            forgetSolo();
            restoreViewState(Module, view);
            // restoreViewState writes straight to wasm (it normally runs just
            // before the panel is rebuilt from scratch), so the checkboxes have to
            // be caught up by hand here -- rebuilding the whole layer list instead
            // would throw away the filter text and open folders with it.
            syncLayerRowsFromModule(Module);
        });
    }

    // Rebuilds just the view rows under the Save row. Each is a full-width button
    // that restores the view, with an ✕ that deletes it -- the same shape as the
    // loaded-file chips in the Display folder.
    function renderNamedViews() {
        for (const controller of viewControllers) controller.destroy();
        viewControllers = [];
        viewsFolder.title(namedViews.length > 0 ? `Views  (${namedViews.length})` : "Views");

        for (const view of namedViews) {
            const controller = viewsFolder.add({ go: () => restoreNamedView(view) }, "go").name(view.name);
            controller.domElement.classList.add("view-row");
            controller.domElement.title =
                `${view.name} — click to put the camera and layer visibility back, ✕ to delete`;
            const remove = document.createElement("span");
            remove.className = "view-delete";
            remove.textContent = "✕";
            remove.title = `Delete "${view.name}"`;
            remove.addEventListener("click", (event) => {
                // The ✕ overlays the row's own <button> without being inside it, so
                // deleting a view can't also restore it on the way out.
                event.stopPropagation();
                deleteNamedView(view);
            });
            controller.domElement.appendChild(remove);
            viewControllers.push(controller);
        }
    }

    // What the host sends back from storage on open. Filtered rather than trusted:
    // this is persisted state that a future version's shape could differ from, and
    // a malformed entry would otherwise build a row that throws on click.
    function setNamedViews(views) {
        namedViews = (Array.isArray(views) ? views : []).filter((view) =>
            view && typeof view.name === "string" && view.name.length > 0 &&
            view.camera && typeof view.camera.zoom === "number" &&
            typeof view.camera.panX === "number" && typeof view.camera.panY === "number");
        renderNamedViews();
    }

    const loadingOverlay = els.loadingOverlay;
    const loadingBarFill = els.loadingBarFill;
    const loadingPhase = els.loadingPhase;
    const loadingPercent = els.loadingPercent;
    const reloadProgress = els.reloadProgress;
    const reloadBarFill = els.reloadBarFill;
    const reloadLabel = els.reloadLabel;
    const loadError = els.loadError;

    // Every load-failure path ends here. Writing the DOM directly rather than
    // going through Module.showLoadError matters: the module itself may be the
    // thing that failed (instantiation rejected, or aborted on OOM mid-parse), in
    // which case `modulePromise.then(...)` never runs and the user would be left
    // staring at a stalled progress bar with no explanation. The wasm side is
    // then told separately, best-effort, so it can clear any half-loaded layers.
    function showFatalError(message) {
        message = String(message);
        fail("[GDS] load failed:", message);
        loadError.textContent = "Could not open this layout\n\n" + message;
        endProgress();
        // Nothing loaded, so there's no cell tree to browse -- and leaving the
        // previous file's one up beside the error would invite clicking rows that
        // frame geometry no longer on screen.
        for (const slot of slots) {
            slot.loaded = false;
            slot.hierarchy = null;
        }
        renderCompareFolder();
        renderHierarchy();
        // The load that was in flight, if any, has failed with this. Also
        // announced on the element, for a page that did not call load() itself
        // (a `src` attribute, a host pushing bytes) and so has no promise.
        settleLoad("reject", new Error(message));
        hostElement.dispatchEvent(new CustomEvent("gds-error", { detail: { message } }));
        modulePromise.then((Module) => {
            Module.showLoadError(message);
            renderLayerList(Module.getLayers());
        }).catch(() => {
            // Module is gone -- the DOM message above is all we can offer.
        });
    }

    function clearFatalError() {
        loadError.textContent = "";
    }

    // describeLoadFailure comes from load-errors.js (its own <script> tag).

    const phaseLabels = {
        fetching: "Fetching layout...",
        decompressing: "Decompressing layout...",
        parsing: "Parsing layout file...",
        flattening: "Flattening hierarchy...",
        triangulating: "Triangulating geometry..."
    };

    // Which of the two progress UIs the current load is driving (see
    // beginProgress). Only one is on screen at a time, so updateProgress writes
    // whichever that is.
    let progressInline = false;

    // inline: keep the viewport as it is and report progress in the top strip.
    // Otherwise take the screen with the full overlay. Reloads pass true only
    // when there's geometry already drawn to keep showing -- blanking the
    // viewport for a reload throws away the very view the reload restores.
    function beginProgress(inline) {
        progressInline = inline;
        // Whatever else happens, this viewer is no longer idle: something has
        // asked it for a layout.
        loadingOverlay.classList.remove("idle");
        loadingOverlay.classList.toggle("hidden", inline);
        reloadProgress.classList.toggle("hidden", !inline);
        updateProgress("parsing", 0, 1);
    }

    // The overlay for work happening outside the viewer: the element or the
    // host fetching the bytes it is about to hand over. Without it the viewer
    // sits on "No layout loaded" for the length of the download and then
    // snaps to a parse, which reads as nothing happening -- and the download
    // is the slow part on anything but localhost.
    //
    // Deliberately not a progress bar: whoever is fetching knows the byte
    // counts and this side does not, so it shows the phase and an empty
    // track rather than a percentage it would have to invent.
    function showLoading(label) {
        clearFatalError();
        progressInline = false;
        loadingOverlay.classList.remove("idle", "hidden");
        reloadProgress.classList.add("hidden");
        loadingPhase.textContent = label || phaseLabels.fetching;
        loadingBarFill.style.width = "0%";
        loadingPercent.textContent = "";
    }

    function endProgress() {
        loadingOverlay.classList.add("hidden");
        reloadProgress.classList.add("hidden");
    }

    function updateProgress(phase, current, total) {
        const label = phaseLabels[phase] || phase;
        const fraction = total > 0 ? current / total : 0;
        const percent = Math.round(fraction * 100);
        // Triangulation reports layers rather than a fraction of the file.
        const detail = phase === "triangulating" ? `Layer ${current}/${total}` : `${percent}%`;
        if (progressInline) {
            reloadBarFill.style.width = `${percent}%`;
            reloadLabel.textContent = `Reloading — ${label} ${detail}`;
            return;
        }
        loadingPhase.textContent = label;
        loadingBarFill.style.width = `${percent}%`;
        loadingPercent.textContent = detail;
    }

    // Registered synchronously (not inside the .then() below) so an 'init'
    // message that arrives before wasm instantiation finishes isn't dropped --
    // window message events aren't queued for late listeners.
    trace("[GDS] resolving the wasm factory on the main thread...");
    // Synchronous handle on the same module modulePromise resolves to. The
    // 'init' handler needs to read the *current* camera/layer state before the
    // incoming parse replaces it, and a .then() would run too late for that.
    let resolvedModule = null;
    // The object handed to createGdstkModule, kept rather than passed inline.
    //
    // Emscripten's MODULARIZE output uses it *as* the Module -- `var Module =
    // moduleArg`, the same object, not a copy -- so writing to it here takes
    // effect immediately, including while the module is still initializing.
    // That window is exactly the one adopt() has to survive: the viewer is
    // usable (and `ready` has resolved) as soon as createViewer returns, which
    // is well before main() runs, so an element can be removed and its viewer
    // adopted by another while the GL context is still being created. main()
    // reads gdsLensRoot as it does that, and a re-point deferred to
    // modulePromise.then() lands after it -- against the shadow root adopt has
    // just emptied, which is a null canvas and a module that fails to load.
    const moduleArgs = {
        // Read by dom_root() in renderer.cpp for its own element lookups.
        // Kept current by adopt() if the viewer later moves.
        gdsLensRoot: viewerRoot,
        preRun: [(Module) => {
            // Emscripten resolves an event/context target by consulting
            // specialHTMLTargets before falling back to
            // document.querySelector, which cannot see into a shadow root.
            // Registering the canvas under the name renderer.cpp asks for is
            // what lets the GL context and every mouse handler bind to an
            // element the document cannot find. preRun is the last point
            // before main() creates that context.
            //
            // Reads viewerRoot live rather than closing over its value, so it
            // is right whichever side of an adopt this runs on. The canvas
            // itself survives either way: adopt moves that node, it does not
            // rebuild it, so a reference taken before the move stays valid.
            Module.specialHTMLTargets["!gdsLensCanvas"] =
                viewerRoot.getElementById("glCanvas");
        }]
    };

    const modulePromise = loadGdstkFactory().then((createGdstkModule) => {
        if (typeof createGdstkModule !== "function") {
            throw new Error(
                "gds-lens-engine.js did not load: createGdstkModule is not defined. "
                + "In the served payload it is a classic <script> that must come "
                + "before gds-lens.js (see gds-lens.html).");
        }
        return createGdstkModule(moduleArgs);
    });
    // The renderer sizes its drawing buffer to the canvas element rather than
    // to the window (resize_canvas in renderer.cpp), so it has to be told when
    // that box changes -- and a window resize is only one of the ways it can.
    // A card grid rewrapping, a panel opening beside the viewer, a framework
    // handing the element a new height: none of those touch the window, and
    // every one of them leaves a buffer that no longer matches the box, which
    // is a stretched layout and a mouse that reads the wrong coordinate.
    //
    // Per element, which is what a page with several viewers needs, and it
    // fires once on observe(), which is how the first real size arrives -- the
    // canvas usually has no layout yet when main() calls resize_canvas.
    function watchCanvasSize(Module) {
        if (typeof ResizeObserver !== "function" || !glCanvas) return;
        if (typeof Module.resizeCanvas !== "function") return;
        canvasResizeObserver = new ResizeObserver(() => {
            // A viewer inside a collapsed or display:none container measures
            // 0x0, and resize_canvas falls back to the window rather than hand
            // GL an empty viewport. Skipping keeps the last good size instead,
            // so reopening the container does not have to undo a reframe.
            if (!glCanvas.clientWidth || !glCanvas.clientHeight) return;
            Module.resizeCanvas();
        });
        canvasResizeObserver.observe(glCanvas);
    }

    // ---- Camera read/write, for an embedder framing the view itself ----
    // getCamera()/setCamera() already exist in wasm (used above for touch
    // pinch, and for reload view-state restore in captureViewState/
    // restoreViewState); these expose them. There is deliberately no
    // camera-*change* notification: interactive pan and zoom live entirely in
    // renderer.cpp's on_mousemove/on_wheel and never call back into JS, and
    // nothing in the viewer needs them to.
    function getCameraFromHost() {
        return modulePromise.then((Module) => Module.getCamera());
    }

    function setCameraFromHost(camera) {
        return modulePromise.then((Module) => Module.setCamera(camera.zoom, camera.panX, camera.panY));
    }

    modulePromise.then(
        (Module) => {
            resolvedModule = Module;
            // main() returns quietly when it could not get a WebGL2 context
            // -- that is what lets the same module run in the worker and in
            // Node, where there is no canvas -- so here, where there is one,
            // ask. Otherwise the user gets a canvas nothing will ever draw
            // into, and a "load" that reports success.
            if (typeof Module.isGlReady === "function" && !Module.isGlReady()) {
                glUnavailable = true;
                showFatalError(GL_UNAVAILABLE);
                return;
            }
            watchCanvasSize(Module);
            if (cacheMinOverride !== null) Module.setCacheMinPolygons(cacheMinOverride);
            // A GPU reset, or the browser reclaiming the context past its
            // per-page cap. The renderer's GL state cannot be rebuilt in place,
            // so this is terminal for the viewer: say so rather than leaving a
            // black canvas. Not preventDefault()ed, deliberately -- with no
            // restore handler there is nothing for `webglcontextrestored` to do.
            glCanvas?.addEventListener("webglcontextlost", () => {
                glUnavailable = true;
                showFatalError(GL_LOST);
            }, { signal: disposeSignal });
            trace("[GDS] main-thread createGdstkModule() resolved OK");
        },
        (err) => {
            fail("[GDS] main-thread createGdstkModule() REJECTED:", err);
            // Nothing else will ever run if this fails, so this is the one place
            // the message has to come from -- showFatalError's own best-effort
            // call into the module simply no-ops on the same rejection.
            showFatalError(`WebAssembly module failed to load: ${describeLoadFailure(err)}`);
        }
    );

    // ---- Theme ----
    // The chrome themes itself off a `theme-light` class on the host element in
    // CSS alone (see the token block in viewer.css). What's left for JS is the half
    // CSS can't reach: the canvas is drawn by renderer.cpp, which owns the
    // background it clears to, the ruler/selection ink, and the fallback layer
    // palette, all three of which assume a near-black background otherwise.
    //
    // Which theme is current is the embedder's to say, since an embedder usually
    // has a better answer than the OS does: a host implementing isLightTheme()
    // decides, and calls the viewer's applyTheme() when its answer changes.
    // Without one, the OS preference is the only signal there is.
    const lightMediaQuery = window.matchMedia("(prefers-color-scheme: light)");

    function detectLightTheme() {
        if (hostCan("isLightTheme")) return !!host.isLightTheme();
        // A host may instead just set the class itself, which is cheaper than
        // implementing a method when it is already rewriting <body> anyway.
        if (rootEl.classList.contains("theme-light")) return true;
        return lightMediaQuery.matches;
    }

    // Null until the first applyTheme(), so it can't match either decision and
    // the initial push to wasm always happens.
    let lightTheme = null;

    function applyTheme() {
        const light = detectLightTheme();
        if (light === lightTheme) return;
        lightTheme = light;
        // Toggling this re-triggers the observer below, which then no-ops on the
        // early return above.
        rootEl.classList.toggle("theme-light", light);
        modulePromise.then((Module) => {
            Module.setTheme(light);
            // setTheme recolors the layers in place (the fallback palette is
            // theme-dependent), so the panel's per-row color chips are stale.
            // Only worth rebuilding once there's a layer list to rebuild -- before
            // the first load renderLayerList would add an empty "Layers" folder.
            const layers = Module.getLayers();
            if (layers.length > 0) renderLayerList(layers);
        });
    }

    // A host that signals a theme switch by rewriting <body>'s class list rather
    // than calling applyTheme() gets picked up here. (This also fires for the
    // debug command's own class toggle, which applyTheme ignores.)
    // Held in a variable so dispose() can disconnect it: an observer on an
    // element keeps firing after the viewer is gone, and it is the one thing
    // here that a dropped reference does not quietly clean up.
    const themeObserver = new MutationObserver(applyTheme);
    themeObserver.observe(rootEl, { attributes: true, attributeFilter: ["class"] });
    lightMediaQuery.addEventListener("change", applyTheme);
    applyTheme();

    // The parse Worker runs its own copy of the wasm module (see wasm-worker.js).
    // How its script is assembled is the host's business, because it is exactly
    // where embedders differ: an ordinary page can fetch the scripts by URL, while
    // a sandboxed webview often cannot reach its own asset URLs from inside a
    // Worker and has to inline them instead.
    function createParseWorker() {
        // A host that cannot serve URLs to a Worker supplies the script itself.
        if (hostCan("createWorker")) return host.createWorker();

        // The bundled ESM build carries the Worker's whole script as text, because
        // a bundled module has no siblings to fetch. See engine-source.esm.js.
        if (workerBundle) {
            trace("[GDS] building worker from the bundled script");
            const blob = new Blob([workerBundle.text()], { type: "text/javascript" });
            return new Worker(URL.createObjectURL(blob), { type: workerBundle.type });
        }

        // Ordinary page: pull the two scripts in by URL. They have to be absolute
        // -- importScripts() inside a blob Worker resolves relative URLs against
        // the blob: URL rather than against the document, so bare filenames here
        // would silently fail to load.
        const url = (name) => JSON.stringify(new URL(name, document.baseURI).href);
        // Same reason, one level deeper: in the default build the .wasm is a
        // separate file, and Emscripten locates it relative to its own script
        // URL -- which inside a blob Worker is the blob:, not the directory the
        // scripts actually came from. Handing the worker the real base is what
        // lets it build a locateFile(); see wasm-worker.js. Harmless for the
        // inline-wasm build, which never looks a binary up.
        const bootstrap =
            `self.gdsLensScriptBase = ${url(".")};\n` +
            `importScripts(${url("gds-lens-engine.js")}, ${url("gds-lens-worker.js")});`;
        trace("[GDS] building worker from document-relative script URLs");
        return new Worker(URL.createObjectURL(new Blob([bootstrap], { type: "application/javascript" })));
    }

    // ---- Moving the viewer to a new host element ----
    // This module's body runs once and cannot be re-run: it holds the GL context,
    // the wasm module and lil-gui's bindings. So when the element is removed and a
    // different one appears -- a framework re-render, an SPA route change -- the
    // answer is to move the viewer into the new element rather than to stand up a
    // second engine, which is impossible anyway.
    //
    // Three things make the move cheap. A <canvas> keeps its WebGL context when it
    // moves in the DOM. Listeners live on nodes, so everything bound inside the
    // shadow tree comes along. And renderer.cpp reads its DOM root from
    // Module.gdsLensRoot on every lookup rather than caching it (see dom_root), so
    // re-pointing that property is all the C++ side needs.
    const adoptCallbacks = new Set();

    function adopt(element) {
        if (!element || element === hostElement) return;
        const next = element.shadowRoot || element.attachShadow({ mode: "open" });
        // Bookkeeping that follows the viewer to its new element. The theme
        // observer and the keyboard claim are both keyed on the element, so
        // both would be left watching a detached node.
        themeObserver.disconnect();
        const hadKeyboard = activeViewer === hostElement;

        // The state classes belong to the viewer, not to whichever element is
        // hosting it: viewer.css selects on them (theme-light, debug,
        // hierarchy-open) and :host() lets a page theme through them.
        for (const name of hostElement.classList) element.classList.add(name);

        // Moved as nodes. Re-serializing through innerHTML would build fresh
        // elements and lose the GL context, every listener and lil-gui's bindings
        // -- the whole point of moving rather than rebuilding.
        while (shadow.firstChild) next.appendChild(shadow.firstChild);

        hostElement = element;
        rootEl = element;
        shadow = next;
        viewerRoot = next;

        themeObserver.observe(rootEl, { attributes: true, attributeFilter: ["class"] });
        watchFocus(next);
        element.addEventListener("pointerdown", () => { activeViewer = element; },
                                 { capture: true, signal: disposeSignal });
        if (hadKeyboard) activeViewer = element;

        // One assignment covers both a live module and one still starting:
        // moduleArgs *is* the Module object (see its declaration above), so
        // this is in place whenever main() gets around to reading it.
        moduleArgs.gdsLensRoot = next;

        // Hosts bind to the element they were given (the default one puts
        // drag-and-drop there), and that element is now detached. Tell them.
        for (const callback of adoptCallbacks) {
            try {
                callback(element);
            } catch (err) {
                fail("[GDS] a host's onAdopt callback threw:", err);
            }
        }
        trace("[GDS] moved the viewer into a new <gds-lens>");
    }

    // ---- The surface a host drives the viewer through ----
    // Each of these was a branch of a postMessage handler. They are plain
    // functions now, so the transport (VS Code's RPC, a page calling them
    // directly, a test) is the host's business rather than this file's.

    // What a compressed layout is allowed to expand to. The geometry built from
    // a file this size fits the engine's 32-bit heap, but the arrays it hands
    // back and the GPU buffers they become take several gigabytes more (see
    // "Limits" in docs/embedding.md), so a cap here fails a hopeless load at the
    // cheap step instead of after a minute of parsing.
    const MAX_LAYOUT_BYTES = 2 * 1024 * 1024 * 1024;

    // Bytes arrive in whichever shape the caller happened to have. Normalized here
    // rather than at each entry point, because gzip is sniffed by looking at the
    // first two bytes and an ArrayBuffer has no [0] to look at -- a compressed
    // file handed over as one would sail past undetected and reach the parser
    // still gzipped.
    function asBytes(source) {
        if (source instanceof Uint8Array) return source;
        if (source instanceof ArrayBuffer) return new Uint8Array(source);
        if (source && source.buffer instanceof ArrayBuffer) {
            return new Uint8Array(source.buffer, source.byteOffset, source.byteLength);
        }
        return source;
    }

    // `reframe` is the top-cell switch's own mode (see setTopCell), not part of
    // the public options: like a reload it keeps the layer visibility, but it
    // frames the new top instead of keeping the camera.
    async function loadLayout(source, { reload = false, slot: slotId = "a", name = null, topCell } = {},
                              { reframe = false } = {}) {
        const slot = slotOf(slotId);
        const bytes = asBytes(source);
        trace("[GDS] init payload: fileData byteLength =", bytes && bytes.byteLength,
                    "reload:", !!reload, "slot:", slot.id);
        if (name !== null) slot.name = name;
        slot.source = bytes;
        // Whatever is selected in this layout, and the index it was found in,
        // describe the file being replaced.
        dropInspector(slot);
        if (selection && selection.slot === slot.id) clearShapeSelection();
        // A reload (and a switch) keeps the chosen top; a different file starts
        // from every top cell again, unless the caller names one.
        if (topCell !== undefined) slot.topCell = topCell || null;
        else if (!reload && !reframe) slot.topCell = null;
        slot.reframe = reframe;
        // A reload supersedes any load still running *for this slot* (the file
        // can change again while a slow one is in flight) -- drop the old
        // worker rather than letting two of them race to upload geometry. The
        // other slot's load is untouched, which is what lets a comparison
        // start both layouts at once.
        if (slot.workers.length > 0) {
            trace("[GDS] superseding an in-flight load for slot", slot.id);
            stopWorkers(slot);
        }
        // ...and tell whoever was awaiting it. The generation is for the load
        // that has not reached its worker yet: one parked on the gzip await
        // below finds on waking that it is no longer the newest, and stops.
        settleLoad("reject", abortError("superseded by a newer load"), slot);
        const generation = ++slot.generation;
        const outcome = new Promise((resolve, reject) => {
            slot.pending = { resolve, reject };
        });
        // Marks the rejection handled for callers who do not await it (a host
        // that fires and forgets). Awaiting callers still see it.
        outcome.catch(() => {});
        if (glUnavailable) {
            showFatalError(glCanvas && typeof glCanvas.getContext === "function" &&
                           glCanvas.getContext("webgl2")?.isContextLost() ? GL_LOST : GL_UNAVAILABLE);
            return outcome;
        }
        showStaleBanner(false);

        // Only meaningful on a reload: on first open there's nothing to keep,
        // and framing the view on the design is exactly what we want.
        // Captured synchronously off resolvedModule rather than through
        // modulePromise: the geometry has to be read *before* the new parse
        // lands, and a .then() would run after this handler returns.
        slot.viewState = null;
        if ((reload || reframe) && resolvedModule) {
            try {
                slot.viewState = captureViewState(resolvedModule);
                // The camera was looking at the old top; the new one is framed
                // after the upload instead.
                if (reframe && slot.viewState) slot.viewState.camera = null;
            } catch (err) {
                // Nothing loaded yet, or the module is wedged -- reload as if
                // it were a first open (framed on the design) rather than
                // failing the reload outright.
                fail("[GDS] could not capture view state, reloading framed:", err);
            }
        }

        // Captured state doubles as the test for "is there a view worth
        // keeping on screen": it's null exactly when nothing is drawn yet, and
        // an empty viewport behind a hairline bar reads as a hung viewer.
        beginProgress(slot.viewState !== null);

        // Gzip comes off here rather than inside the wasm module. Detection is by
        // magic number, not by filename, so a ".gds" that is secretly gzipped
        // opens too -- which is how these arrive out of some flows. Doing it on
        // this side also keeps a second full copy of the file out of the 32-bit
        // heap, which is the one address space that can least afford it.
        let parseBytes = bytes;
        if (looksGzipped(bytes)) {
            updateProgress("decompressing", 0, 0);
            const decoded = await decodeLayoutBytes(bytes, MAX_LAYOUT_BYTES);
            // Superseded while decompressing; the newer load already rejected
            // this one's promise.
            if (generation !== slot.generation) return outcome;
            if (!decoded.ok) {
                fail(`[GDS] gzip expansion failed (${decoded.reason}):`, decoded.detail);
                showFatalError(describeDecodeFailure(decoded));
                return outcome;
            }
            trace("[GDS] expanded gzip:", bytes.byteLength, "->", decoded.bytes.byteLength, "bytes");
            parseBytes = decoded.bytes;
        }

        startParse(parseBytes, slot);
        return outcome;
    }

    // Drops the second layout, leaving the viewer showing one again. The
    // camera stays where the user left it: unloading the layout they were
    // comparing against is no reason to move the view off what they were
    // reading.
    function unloadSlot(slotId = "b") {
        const slot = slotOf(slotId);
        stopWorkers(slot);
        dropInspector(slot);
        if (selection && selection.slot === slot.id) clearShapeSelection();
        settleLoad("reject", abortError("the slot was unloaded"), slot);
        slot.loaded = false;
        slot.name = null;
        slot.hierarchy = null;
        slot.viewState = null;
        slot.source = null;
        slot.topCell = null;
        slot.topCells = [];
        slot.root = null;
        return modulePromise.then((Module) => {
            Module.clearSlot(slot.index);
            renderCompareFolder();
            renderHierarchyCrumb();
            renderLayerList(Module.getLayers());
            renderHierarchy();
            refreshRulerRow(Module);
        });
    }

    function applyLyp(name, text) {
        modulePromise.then((Module) => {
            Module.loadLypText(text);
            renderLayerList(Module.getLayers());
        });
        setLypChip(name || null);
    }

    function applyMarkers(name, text) {
        modulePromise.then((Module) => {
            let model;
            try {
                // Format sniffed by content (lyrdb XML vs ASCII DRC) --
                // see marker-parsers.js, loaded via its own <script> tag.
                model = parseMarkerFile(text, DOMParser);
            } catch (err) {
                fail("[GDS] marker parse failed:", err);
                removeMarkerBrowser();
                currentMarkers = null;
                Module.clearMarkers();
                setMarkerChip(name || null);
                markerController.domElement.title = `Failed to parse ${name}: ${err.message || err}`;
                return;
            }
            currentMarkers = model;
            Module.setMarkers(flattenMarkerModel(model));
            // The slider state outlives marker swaps; wasm resets selection
            // on setMarkers but keeps opacity, so re-assert both explicitly.
            Module.setMarkerOpacity(markerUiState.opacity);
            selectedMarkerId = -1;
            renderMarkerBrowser(model);
            setMarkerChip(name || null);
        });
    }

    function goToPointFromHost(x, y) {
        // "GDSLens: Go to Coordinate". The host has already read the typed text
        // into a µm pair (see coord-parse.js), so all that's left here is the
        // pan -- the zoom is deliberately untouched, since a pasted coordinate
        // doesn't say how much around it you want to see (see goToPoint in
        // renderer.cpp). Only this side knows whether the point is inside the
        // layout, so the answer goes back for the host to report -- and is also
        // returned, so a caller driving the viewer directly does not have to
        // implement onGotoResult just to learn whether it landed.
        return modulePromise.then((Module) => {
            const onScreen = Module.goToPoint(x, y);
            // A crosshair on the coordinate itself, which fades out after a
            // couple of seconds (see draw_goto_flash in renderer.cpp). Panning
            // alone leaves you looking at a screen of layout with nothing
            // saying which part of it is the coordinate you pasted -- and when
            // clamp_pan has to hold the camera inside the design, it isn't even
            // the middle of the screen.
            Module.flashPoint(x, y);
            hostCall("onGotoResult", { ok: !!onScreen, x, y });
            return !!onScreen;
        });
    }

    function toggleDebug() {
        // "Toggle Debug Tools" -- show/hide the debug entry point (the button
        // that opens #debugPanel, which holds both the engine readout and the
        // log), hidden by default, see viewer-shell.html.
        rootEl.classList.toggle("debug");
    }

    const viewer = {
        // The element the viewer is mounted in. A host needs it to scope anything
        // it binds to the viewer's own surface -- drag-and-drop above all, which
        // on `window` would preventDefault every drag in the embedding page and
        // quietly break the host's own drop targets.
        get element() {
            return hostElement;
        },
        // Called with the new element when the viewer moves (see adopt). Returns a
        // function that unregisters. A host that binds anything to `element` needs
        // this, or its listeners stay on an element that is no longer in the page.
        onAdopt(callback) {
            adoptCallbacks.add(callback);
            return () => adoptCallbacks.delete(callback);
        },
        load: loadLayout,
        // Which top cell is drawn, and a way to change it: the hierarchy's
        // "Show as new top" is setTopCell.
        getTopCells,
        setTopCell,
        // For the wait before load(): a host (or the element) that is fetching
        // bytes says so, instead of leaving the viewer looking idle.
        showLoading,
        showError: showFatalError,
        setLyp: applyLyp,
        setMarkers: applyMarkers,
        showStale: (text) => showStaleBanner(true, text),
        goToPoint: goToPointFromHost,
        toggleDebug,
        // For a host whose theme can change after load, to re-ask isLightTheme().
        applyTheme,
        // For a host whose stored views can change after open (another editor on
        // the same layout saving one, say) rather than only being read once.
        setNamedViews,
        // Camera read/write, for an embedder framing the view itself -- a
        // deep link, a minimap, a "show me this cell" button. Thin
        // pass-throughs over wasm exports that already existed for other
        // reasons (touch pinch, reload view-state restore).
        getCamera: getCameraFromHost,
        setCamera: setCameraFromHost,
        // The layer table, and a programmatic way to toggle one. getLayers is
        // the only way to read a layer's name, group, colors and counts, which
        // is what an embedder building its own layer UI needs.
        getLayers: () => modulePromise.then((Module) => Module.getLayers()),
        // Keeps the layer panel's own checkboxes in step with the change, the
        // same way restoreViewState already does after a reload.
        setLayerVisible: (layer, datatype, visible) =>
            modulePromise.then((Module) => {
                Module.setLayerVisible(layer, datatype, visible);
                syncLayerRowsFromModule(Module);
            }),
        // Rulers, for an embedder that wants to place or read them itself --
        // annotating a review, say. addMeasurement appends a finished ruler;
        // see renderer.cpp for why it never disturbs distance mode or a ruler
        // the user is part-way through placing.
        getMeasurements: () => modulePromise.then((Module) => Module.getMeasurements()),
        addMeasurement: (x0, y0, x1, y1) =>
            modulePromise.then((Module) => {
                Module.addMeasurement(x0, y0, x1, y1);
                refreshRulerRow(Module);
            }),
        clearMeasurements: () =>
            modulePromise.then((Module) => {
                Module.clearMeasurements();
                refreshRulerRow(Module);
            }),
        // Edge pairs (Angle mode), the same way: read them with the angle and
        // closest distance their labels show, or add finished ones.
        getEdgeMeasurements: () => modulePromise.then((Module) => Module.getEdgeMeasurements()),
        addEdgeMeasurement: (a, b) =>
            modulePromise.then((Module) => {
                Module.addEdgeMeasurement(a.x0, a.y0, a.x1, a.y1, b.x0, b.y0, b.x1, b.y1);
                refreshRulerRow(Module);
            }),
        // ---- Comparison ----
        // Unloads the second layout, dropping back to a single-layout viewer.
        // load(data, { slot: "b" }) is what put it there; see loadLayout.
        unload: unloadSlot,
        // 0 shows only the first layout, 1 only the second, and anything
        // between crossfades them. The Compare folder's slider is this.
        setBlend: setCompareBlend,
        getBlend: () => compareState.blend,
        // ---- Selection ----
        // The shape a click selected, the same click made programmatically
        // (world µm; `index` steps down through the shapes under the point),
        // and Escape's clearing of it. Each change is also a gds-select event.
        getSelection: () => selection,
        getSelections: () => (selection ? [...extraSelections, selection] : []),
        selectAt: (x, y, index = 0) => pickAt(x, y, index),
        clearSelection: clearShapeSelection,
        // ---- Keyboard ----
        // For a host that binds the viewer's keys itself (see shortcuts() in
        // the host interface): runs what the key would have run, and re-reads
        // the bindings after the user changes them.
        runAction,
        refreshShortcuts
    };

    // Controls whose host service is missing have nothing behind them, so they
    // are removed rather than left to do nothing when clicked. lil-gui prefixes
    // its class names (.lil-controller, not .controller), and an optional-chained
    // remove() on a selector that matches nothing fails silently, so getting this
    // wrong leaves dead controls rather than an error.
    const controllerRow = (controller) => controller.domElement.closest(".lil-controller");
    if (!hostCan("pickLyp")) controllerRow(lypController)?.remove();
    if (!hostCan("pickMarkers")) controllerRow(markerController)?.remove();
    if (!hostCan("saveViews") && !hostCan("promptViewName")) {
        controllerRow(saveViewController)?.remove();
    }

    Promise.resolve(hostCall("loadViews", viewer)).then((views) => {
        if (views) setNamedViews(views);
    });
    Promise.resolve(hostCall("loadDisplay", viewer)).then(applyStoredDisplay);

    hostCall("connect", viewer);

    // Tears down whatever Workers a slot still has parsing for it, and forgets
    // the partial results they had posted. Safe to call on a slot with none.
    function stopWorkers(slot) {
        for (const worker of slot.workers) worker.terminate();
        slot.workers = [];
        slot.shardResults = null;
        slot.shardProgress = null;
    }

    // The phases renderer.cpp reports, in the order it reports them. Used to
    // fold several shards' progress into one bar: they run the same phases at
    // the same time but not at the same rate.
    const PARSE_PHASES = ["parsing", "hierarchy", "flattening", "triangulating"];

    // One bar out of N shards, driven by whichever shard is furthest behind --
    // the load is not done until the slowest one is, so reporting anything
    // more optimistic would mean a bar that sits at 100% while the viewer is
    // still working. Within that phase the shards' counts are summed, which is
    // what makes the triangulation readout ("Layer 340/2350") mean the whole
    // design again rather than one shard's share of it.
    function reportShardProgress(slot) {
        const seen = slot.shardProgress;
        if (!seen) return;
        let slowest = PARSE_PHASES.length;
        for (const shard of seen) {
            const rank = shard ? PARSE_PHASES.indexOf(shard.phase) : -1;
            if (rank < slowest) slowest = rank;
        }
        if (slowest < 0 || slowest >= PARSE_PHASES.length) return;
        const phase = PARSE_PHASES[slowest];
        let current = 0;
        let total = 0;
        for (const shard of seen) {
            const counts = shard && shard.byPhase[phase];
            if (!counts) continue;
            // A shard already past this phase finished all of it.
            current += shard.phase === phase ? counts.current : counts.total;
            total += counts.total;
        }
        updateProgress(phase, current, total);
    }

    // One shard's own copy of the file. There is no sharing it between Workers
    // -- that is what SharedArrayBuffer would have been for, and the whole
    // reason this is several Workers rather than several threads -- so each
    // gets a copy. The original is never handed over: the slot keeps it to
    // parse again from when the top cell changes (see setTopCell).
    //
    // Copies are made one at a time and transferred immediately, so the main
    // thread holds the file plus at most one copy rather than N of them.
    function fileCopyFor(bytes) {
        return bytes.slice().buffer;
    }

    // Works out how to split this layout's parse, starts a Worker per shard,
    // and hands each the slice of layers it is responsible for.
    function startParse(fileData, slot) {
        const bytes = asBytes(fileData);
        let shards = null;
        const wanted = shardOverride || shardCount(bytes.byteLength);
        if (wanted > 1) {
            // Cheap enough to do on the main thread with the progress overlay
            // already up: a header walk over even a very large layout is under
            // a fifth of a second, against the seconds the parse itself takes.
            // Null back means the file is not GDSII (OASIS's records are not
            // laid out this way) or its records did not tile cleanly, and
            // either way there is nothing to partition on -- so the load falls
            // back to the single Worker it has always used.
            const scanStart = performance.now();
            shards = planShards(scanGdsTags(bytes), wanted);
            trace("[GDS] tag scan took", Math.round(performance.now() - scanStart), "ms;",
                  shards ? `splitting the parse ${shards.length} ways` : "parsing in one worker");
        }
        if (!shards) shards = [null];

        slot.shardResults = new Array(shards.length).fill(null);
        slot.shardProgress = new Array(shards.length).fill(null);

        for (let index = 0; index < shards.length; index++) {
            let worker;
            try {
                worker = createParseWorker();
                trace("[GDS] new Worker() constructor returned OK");
            } catch (err) {
                fail("[GDS] failed to build/start worker:", err);
                showFatalError(`Failed to create worker: ${err.message || err}`);
                stopWorkers(slot);
                return;
            }
            slot.workers.push(worker);
            const shard = shards[index] === null
                ? null
                : { index, count: shards.length, ...shards[index] };
            startWorker(worker, fileCopyFor(bytes), slot, index, shard);
        }
    }

    function startWorker(worker, transfer, slot, index, shard) {
        // Only fires for the Worker failing to start at all (e.g. its script
        // URL rejected by CSP) -- failures inside the worker's own async code
        // are reported via a 'gdsResult' message instead (see wasm-worker.js),
        // since a Worker's unhandled promise rejections don't reach this
        // handler.
        worker.onerror = (err) => {
            fail("[GDS] worker.onerror fired:", err.message, "at", err.filename + ":" + err.lineno + ":" + err.colno, err.error);
            showFatalError(`Worker failed to start: ${err.message || err}`);
        };
        worker.onmessageerror = (err) => {
            fail("[GDS] worker.onmessageerror fired (structured-clone failure):", err);
            showFatalError("Worker message failed to deserialize -- see devtools console");
        };
        worker.onmessage = (workerEvent) => {
            const workerMessage = workerEvent.data;
            if (workerMessage.type === "gdsLog") {
                // Relayed from wasm-worker.js's console.log/error patch --
                // the worker has no DOM to render its own debug panel into.
                appendDebugLine("[worker] " + workerMessage.text, workerMessage.level === "error");
                return;
            }
            // Deliberately logging the type and not the whole workerMessage: the
            // 'gdsResult' message carries the entire parsed geometry (every
            // layer's outline/fill vertex arrays), and trace() JSON.stringifies
            // whatever it is given into #debugLog -- serializing and
            // DOM-inserting the whole design on every load was the dominant cost
            // of moving parsing into a Worker at all, swamping whatever the
            // off-main-thread parse saved.
            trace("[GDS] main thread received worker message:", workerMessage.type);
            // A message from a Worker this slot has already let go of: a
            // superseded load, or a sibling shard's failure that tore the rest
            // down. Its geometry is not wanted and its progress is not ours.
            if (!slot.workers.includes(worker)) return;
            if (workerMessage.type === "gdsProgress") {
                const seen = slot.shardProgress[index] || { phase: null, byPhase: {} };
                seen.phase = workerMessage.phase;
                seen.byPhase[workerMessage.phase] =
                    { current: workerMessage.current, total: workerMessage.total };
                slot.shardProgress[index] = seen;
                reportShardProgress(slot);
            } else if (workerMessage.type === "gdsResult") {
                // Free this Worker's copy of the geometry before uploading
                // ours: on a big design both sides holding it at once is what
                // tips a borderline load over the edge. The shard's result is
                // kept -- the structured clone made it ours when it arrived.
                worker.terminate();
                slot.workers = slot.workers.filter((candidate) => candidate !== worker);
                if (!workerMessage.ok) {
                    // One shard failing means the design would be uploaded
                    // with layers missing, so the load fails whole.
                    stopWorkers(slot);
                    showFatalError(workerMessage.error);
                    return;
                }
                slot.shardResults[index] = workerMessage;
                if (slot.shardResults.some((result) => result === null)) {
                    trace("[GDS] shard", index, "done;",
                          slot.shardResults.filter((r) => r === null).length, "still parsing");
                    return;
                }
                const merged = mergeShardResults(slot.shardResults);
                slot.shardResults = null;
                slot.shardProgress = null;
                uploadParse(merged, slot);
            }
        };
        trace("[GDS] posting 'parse' message to worker...");
        // `debug` is whether the worker may write to the real console as well
        // as relaying to the panel; see the console patch in wasm-worker.js.
        // `root` is the cell to draw as the top, null for all of them.
        worker.postMessage(
            { type: "parse", fileData: transfer, debug: traceToConsole, shard, root: slot.topCell,
              instanceThreshold: instanceThresholdOverride ?? undefined },
            [transfer]
        );
        trace("[GDS] worker.postMessage('parse') call returned");
    }

    // Everything after the parse: the geometry goes to the GL side and the
    // panels are rebuilt around it.
    function uploadParse(workerMessage, slot) {
        trace("[GDS] load succeeded, layer count:", workerMessage.layers.length);
        modulePromise.then((Module) => {
            // A load started before the module came up and found out it
            // has no context: uploadLayers would no-op and the load
            // would report success with nothing on screen.
            if (glUnavailable) {
                showFatalError(GL_UNAVAILABLE);
                return;
            }
            // uploadLayers is the other place a big layout can run out of
            // memory -- the parse fit in the worker, but this thread's
            // module now has to hold the same geometry plus its VBOs. An
            // unhandled throw here would leave the progress bar spinning
            // forever, so surface it like any other load failure.
            try {
                Module.uploadLayers(workerMessage.layers, workerMessage.instanceGroups,
                                    workerMessage.bbox, slot.index);
            } catch (err) {
                showFatalError(describeLoadFailure(err));
                return;
            }
            clearFatalError();
            // Put the camera and per-layer visibility back before the
            // panel is rebuilt, so renderLayerList reflects the restored
            // checkboxes rather than the fresh load's defaults.
            if (slot.viewState) {
                try {
                    restoreViewState(Module, slot.viewState);
                } catch (err) {
                    fail("[GDS] could not restore view state:", err);
                }
                slot.viewState = null;
            }
            // A new top is framed whether or not another layout is on screen:
            // the user asked to look at this cell. With two loaded, the fit
            // covers both, as it does for Reset View.
            if (slot.reframe) {
                Module.resetView();
                slot.reframe = false;
            }
            slot.loaded = true;
            slot.hierarchy = workerMessage.hierarchy || null;
            slot.topCells = workerMessage.topCells || [];
            slot.root = workerMessage.root || null;
            // The chosen cell is gone from the file (a reload after it was
            // renamed or deleted), so the parse drew the default instead.
            if (!slot.root) slot.topCell = null;
            renderCompareFolder();
            renderHierarchyCrumb();
            renderLayerList(Module.getLayers());
            renderHierarchy();
            applyPorts(Module, workerMessage.ports, workerMessage.hierarchy);
            // There's a view to save from now on (see viewsFolder.hide()).
            viewsFolder.show();
            // uploadLayers drops the rulers -- they were anchored to the
            // geometry this load just replaced.
            refreshRulerRow(Module);
            // The other slot may still be parsing: a comparison starts
            // both layouts at once, and taking the progress overlay
            // down on the first one to land would report a load that
            // is only half done.
            if (!anyLoadInFlight()) endProgress();
            trace("[GDS] done, progress hidden");
            hostElement.dispatchEvent(new CustomEvent("gds-load", {
                detail: {
                    slot: slot.id,
                    layerCount: workerMessage.layers.length,
                    cellCount: workerMessage.hierarchy ? workerMessage.hierarchy.cellCount : 0,
                    portCount: workerMessage.hierarchy ? workerMessage.hierarchy.portCount || 0 : 0,
                    topCell: slot.root
                }
            }));
            settleLoad("resolve", undefined, slot);
        }, (err) => {
            showFatalError(`WebAssembly module failed to load: ${err && err.message ? err.message : err}`);
        });
    }

    // Handed back to <gds-lens>: `viewer` is the surface (also given to the
    // host through connect), `adopt` moves this viewer into a different
    // element, and `dispose` detaches what would otherwise outlive it.
    return { viewer, adopt, dispose };
}
