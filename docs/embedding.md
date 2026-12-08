# Embed the viewer

How to put the viewer somewhere other than a plain page: what a host is, which
of the three builds to reach for, and what the WebAssembly module can and
cannot do.

For the element's own API, see [the README](../README.md#the-gds-lens-element).
React specifically is covered in [React integration](react.md).

[`examples/multi-view.html`][example] is a working page of six viewers on the
default host: layouts arriving from `src` and from a button, a `.lyp` and a
marker database applied to one of them alone, and a viewer created and released
on demand. It is in the repository rather than in the package, so that link
goes to GitHub.

[example]: https://github.com/EthanLowenthal/GDS-Lens/blob/main/examples/multi-view.html

## The `ViewerHost` interface

The viewer never touches the environment directly. Anything only an embedder
can do goes through a host object, which you install as `window.gdsLensHost`
before the element script runs. Leave it unset and a default host handles a
plain web page: `<input type=file>` for the pickers, `localStorage` for saved
views, `prompt()` for a name, plus `?src=` and drag-and-drop for loading.

Two things the default host does to the page, both of which a replacement host
inherits responsibility for and neither of which the element itself does: it
publishes the viewer surface as `window.gdsLens`, so a plain page can drive it
from a script tag or the console; and it binds drag-and-drop to the
`<gds-lens>` element rather than to `window`, which leaves the rest of the
page's own drop targets alone.

Every method is optional. The viewer hides the control for anything a host
does not implement, so a read-only embed can supply almost none of it. A host
can implement any of the following methods:

| Method | Returns | Called when |
|---|---|---|
| `pickLyp()` | `Promise<{name, text} \| null>` | The user asks for a `.lyp`. `null` means cancelled. |
| `unloadLyp()` | `void` | The loaded `.lyp` is dismissed. |
| `pickMarkers()` | `Promise<{name, text} \| null>` | The user asks for a marker database. |
| `unloadMarkers()` | `void` | The loaded marker database is dismissed. |
| `loadViews(viewer)` | `Promise<View[]>` | Once at mount, for saved camera positions. |
| `saveViews(views, viewer)` | `void` | The saved-view set changed. Persist it. |
| `loadDisplay(viewer)` | `Promise<DisplayPrefs \| null>` | Once at mount, for the Display toggles (Fill, Text, Ports, Merge Overlaps, Spotlight, Grid). Fill is stored as two booleans: `showInfill` (Hatch or Solid) and `solidFill` (Solid) to start with. |
| `saveDisplay(prefs, viewer)` | `void` | The user flipped a Display toggle. Persist all of them. |
| `promptViewName(existing)` | `Promise<string \| null>` | A view is being saved. `existing` is the names already used. |
| `requestReload()` | `void` | The user asks to re-read the layout. |
| `setAutoReload(on)` | `void` | The user asks to always reload on change. |
| `onGotoResult({ok, x, y})` | `void` | A `goToPoint` call finished, reporting whether it landed inside. |
| `isLightTheme()` | `boolean` | The viewer needs to know the theme. Defaults to the OS preference. |
| `createWorker()` | `Worker` | The parse Worker is needed. Where the scripts cannot be fetched by URL, override this. |
| `shortcuts()` | `Promise<{label, keys, action?}[]>` | At mount, each time the Keyboard Shortcuts dialog opens, and on `refreshShortcuts()`. Implementing it takes over the rebindable keys; see [Keyboard shortcuts](#keyboard-shortcuts). |
| `customizeShortcuts()` | `void` | The user clicks Customize in the Keyboard Shortcuts dialog. Without it, the dialog has no Customize button. |
| `setKeyboardContext(active)` | `void` | Once at mount, then whenever it changes: `true` while the page has focus and that focus is not in a text field. |
| `connect(viewer)` | `void` | At mount, handing you the surface described in the following section. |

### The viewer surface

`connect(viewer)` gives you the other direction, for pushing into the viewer
rather than answering it:

| Method | Description |
|---|---|
| `load(bytes, {reload, slot, name, topCell})` | Display a layout from bytes. |
| `showLoading(label?)` | Say that a layout is on its way. Call it before fetching the bytes: a viewer that has not been handed anything shows "No layout loaded", and without this that is what it shows for the length of the download. |
| `showError(message)` | Show a fatal error. |
| `setLyp(name, text)` | Apply layer properties. |
| `setMarkers(name, text)` | Apply a marker database. |
| `showStale(text)` | Offer a reload, for when the file changed underneath. |
| `goToPoint(x, y)` | Center on a coordinate. |
| `toggleDebug()` | Show or hide the debug panel. |
| `setNamedViews(views)` | Replace the saved-view set. |
| `applyTheme()` | Re-ask `isLightTheme()` after a theme change. |
| `getTopCells(slot?)` | The file's own top cells, and the cell drawn as the top (`null` when all of them are drawn). Returns the value directly, not a promise. |
| `setTopCell(name, slot?)` | Draw one cell as the top, or `null` for every top cell. See [Choosing the top cell](#choosing-the-top-cell). |
| `runAction(action)` | Do what one of the viewer's keys does: `"toggleHierarchy"`, `"focusFind"`, `"toggleMeasure"`, `"previousMarker"`, `"nextMarker"`, or `"showShortcuts"` to open the Keyboard Shortcuts dialog. Unknown actions are ignored. |
| `refreshShortcuts()` | Ask `shortcuts()` again, after the user changed a binding. See [Keyboard shortcuts](#keyboard-shortcuts). |
| `getSelection()` | The selected shape as a `ShapeInfo`, or `null`. Returns the value directly, not a promise. |
| `getSelections()` | Everything selected as `ShapeInfo`s, oldest first; the last is `getSelection()`'s. Returns the value directly, not a promise. |
| `selectAt(x, y, index?)` | Select the shape under a point in microns, as a click does. See [Selecting a shape](#selecting-a-shape). |
| `clearSelection()` | Clear the selection, as `Esc` does. |
| `element` | The `<gds-lens>` the viewer is mounted in. Bind anything of your own to this rather than to `window`, so it stays inside the component. |

`load()` resolves once the layout is on screen and rejects when it fails (or
when a newer load supersedes it, with an `AbortError`). The viewer also
dispatches `gds-load` and `gds-error` on `element` for every load, however it
was started, and `gds-select` whenever the selected shape changes; see
[Events](../README.md#events).

### Two layouts in one viewer

A viewer holds up to two layouts at once, to compare two revisions of a design.
They are drawn through one camera into one canvas, by one control panel, with
one set of rulers over both:

```js
const element = document.querySelector("gds-lens");
await element.load(oldBytes);                                   // slot "a"
await element.load(newBytes, { slot: "b", name: "rev-b.gds" }); // alongside it
await element.setBlend(0.5);                                    // overlay them
```

That is the whole of it. There is no second element, nothing to keep in step
and no event to listen for, because there is only one of everything: the two
layouts cannot disagree about where the view is, which layers are on, or what
mode the viewer is in.

| Method | Does |
|---|---|
| `load(source, { slot })` | `"a"` (the default) or `"b"`. Replaces only that slot. A second layout arriving does not move the camera off what you are reading. |
| `unload(slot)` | Drops that layout, leaving a single-layout viewer. |
| `setBlend(t)` / `getBlend()` | Crossfade: `0` shows only A, `1` only B, between overlays them. |

With two loaded, the panel grows a **Compare** folder holding the blend
slider, an optional per-layout tint, and the difference highlight. The layer
list lists the **union** of both layouts' layers, and marks with an A or B chip
any layer only one of them has -- which is how an added or removed layer shows
up at all. The hierarchy browser roots both designs' cell trees, and cell and
label searches run over both, with the same chips on the hits.

`getLayers()` reports a `source` (`0` for slot A, `1` for slot B) on every
entry, and returns `10/0` twice when both layouts have it; the two are not
merged, because the comparison has to draw and difference them against each
other. `setLayerVisible()` applies to both, deliberately: a layer visible in
one layout and hidden in the other would make them look different for a reason
that has nothing to do with the designs.

#### The difference highlight

The Compare folder's "Highlight differences" marks, per (layer, datatype),
where the two layouts disagree: one colour where only A has geometry, another
where only B does. Both rasterize through the same camera into the same
coverage mask in the same frame, so geometry that is genuinely identical
cancels exactly and leaves no fringe along shared edges.

It is a difference of what is *drawn*, at the resolution you are viewing, not
a geometric XOR. Differences below about half a pixel at the current zoom are
ignored -- otherwise a full-chip view lights up every edge in the design -- so
zoom in to resolve a smaller one, where the same comparison re-runs at the new
scale. It will tell you where to look; it cannot give you an area.

#### What is shared, and what that costs

One camera means one pan-clamp box, computed over the **union** of both
layouts' extents, so neither design has a corner the view refuses to reach.
One set of rulers means a load into *either* slot clears them, as a load
always has, because they anchor to geometry that may be the geometry being
replaced. And one marker overlay and one `.lyp` apply to both, since both are
about how a layout is drawn rather than about which layout it is.

Overlaying assumes the two layouts share a coordinate origin. Two revisions of
one design normally do; there is no per-layout offset.

### Choosing the top cell

A top cell is a cell that no other cell in the file places. A file can have
several, and the viewer draws all of them by default. `setTopCell(name)` draws
one cell instead: that cell and everything it places, at the cell's own origin,
with the camera framed on it. The name can be any cell in the file, not only a
top cell. `setTopCell(null)` goes back to every top cell.

```js
const element = document.querySelector("gds-lens");
const { cells, current } = await element.getTopCells();  // ["TOP_A", "TOP_B"], null
await element.setTopCell("TOP_B");
await element.setTopCell("PIXEL");                       // a cell TOP_B places
await element.setTopCell(null);                          // back to both tops
```

In the viewer, each of a file's top cells is a root row in the hierarchy, and
the **Show as new top** button (⤒ on a row) calls this method for that row's
cell. **Back** above the tree, or `Esc`, calls it with `null`. Everything that describes the design follows the chosen top:
the layer list and its shape counts, the hierarchy tree, cell and label search,
the **Ports** folder, ruler snapping, and the camera's bounds.

The viewer keeps the bytes it was given and parses them again with the chosen
cell as the root, so a switch takes about as long as the first load of that
part of the design. It does not ask the host for the file again. Keeping the
bytes costs memory equal to the file's size, or its compressed size for a
gzipped file.

The choice is per slot: with two layouts loaded, each has its own, and
`setTopCell(name, "b")` changes only the second. A reload (`load(bytes,
{ reload: true })`) keeps the choice while the file still has a cell by that
name, and draws every top cell otherwise. Loading a different file starts
from every top cell, unless `load()` is given a `topCell`.

Layer visibility is kept across a switch. Rulers are dropped, as they are on
any load. Saved views and marker coordinates are in the coordinates of
whatever top was drawn when they were made, so they do not line up after
opening a placed cell, which sits at its own origin.

### Selecting a shape

In Pan mode, a click on the canvas selects the shape under the pointer whose
outline is nearest it. A press counts as a click when the pointer moves no
more than 4 pixels before it is released; a longer movement pans and selects
nothing. Nearest outline first means a click inside a small shape selects it
rather than a large shape that encloses it, such as a cell boundary, while a
click on the large shape's own edge selects that. Ties go to the smaller
shape, then to the layer drawn last. Shapes on hidden layers are skipped, and so is a layout
crossfaded fully out. A click within 3 pixels of a shape's edge counts as on
it, so a thin wire can be picked without zooming in.

Clicking the same spot again, without zooming, selects the next shape under it,
and wraps around after the last. Clicking empty space, `Esc`, or the card's ✕
clears the selection. In Distance mode, clicks place rulers as before.

#### Text labels

While the Display folder's **Text** toggle is on, a click also selects the
layout's text labels (GDSII and OASIS TEXT elements). A label is selectable
only where it is drawn: Text is on, its layer is visible, and in a comparison
its layout is not crossfaded fully out. With Text off, a click on a label's
text selects the shape under it.

Labels are drawn upright at a fixed size on screen, so a label is hit on the
box its text is drawn in at the current zoom, and within 3 pixels of that box.
A click on the label's anchor point also hits it. A label is ordered among the
shapes by its distance from the click to that box, which is 0 for a click on
its text. When a label and a shape are the same distance away, the label comes
first. Clicking the same spot again steps through the shapes and labels there
together. Turning Text off clears a selected label.

The selected label's text box is outlined in the same dashed style. Its card
shows:

- the layer, by number and by its `.lyp` name, with its color;
- the text, exactly as the layout stores it, spaces included;
- the cell that holds the label, which opens into the path to it from the top
  cell drawn when clicked, marked with the placement the click was in, as for
  a shape;
- with two layouts loaded, which one it is from;
- the anchor point in µm, with as many decimals as the file's database unit
  has;
- the rotation in degrees and the magnification, when they are not 0 and 1.
  Both combine the label's own values with the placements above it. The viewer
  draws the text upright and at the same size whatever they are.

**Show as new top** shows the label's cell as the top, **Center** centers the
view on the anchor at the current zoom, as a label search does, and **Copy**
puts the card's text on the clipboard.

The selected shape is outlined in the same dashed style as a selected hierarchy
row, and a card describes it:

- the layer, by number and by its `.lyp` name, with its color;
- the cell whose own geometry holds the shape, shown as a tag. Clicking it
  shows the path to it from the top cell drawn, such as
  `TOP > ring_array > ring [2,1]`, and the card keeps showing paths until it is
  clicked again. **Details** always shows the whole path, and **Copy** includes
  both a `Cell` and a `Path` line. A cell its parent places
  more than once is marked with the placement the click was in: `#2` for the
  second of several references to it, `[2,1]` for column 2, row 1 of an array;
- its bounding box, width and height, area, perimeter and vertex count, in µm,
  with as many decimals as the file's database unit has;
- with two layouts loaded, which one it is from;
- its GDSII or OASIS properties, when it has any. The card lists the first
  four, each cut to one line, and says how many more there are.

The card's **Details** button opens a dialog with everything the card shows,
every property in full, and the properties of each cell and reference on the
path to the shape, which is where a generator records which instance a shape
belongs to. With more than ten properties it has a filter box, and **Copy
all** copies the dialog as text. In the hierarchy panel, a row's **ⓘ** button
opens the same dialog for that cell (its properties, the properties of the
references that place it, grouped by list, and its ports), and the one in the
panel's header for the library (its name, file, database unit and
properties). `ShapeInfo.properties` and each path step's `cellProperties` and
`referenceProperties` carry the same lists.

The card's **Show as new top** button calls `setTopCell` for the shape's cell,
**Center** zooms to the shape, and **Copy** puts the card's text on the
clipboard. Where the host blocks the clipboard, the card's text can be
selected and copied instead.

```js
const element = document.querySelector("gds-lens");
const shape = await element.selectAt(12.5, 40);   // world µm; null if nothing is there
if (shape) console.log(shape.pathText, shape.area);
await element.selectAt(12.5, 40, 1);             // the shape under that one
element.addEventListener("gds-select", (event) => {
    showInMyPanel(event.detail);                  // a ShapeInfo, or null when cleared
});
```

A `ShapeInfo` carries the fields the card shows (`layer`, `datatype`,
`layerName`, `cell`, `path`, `pathText`, `bbox`, `width`, `height`, `area`,
`perimeter`, `vertexCount`, `slot`), the polygon's world-space vertices as
`points`, and `index` and `count` for its place among the shapes and labels
under the point. See `types/gds-lens.d.ts`.

`kind` says what was picked. It is `"polygon"` for a shape and `"label"` for a
text label. Every field a polygon has, a label has too, with the same type, so
code that only knows about shapes keeps working. A label's `ShapeInfo` differs
from a polygon's in these fields:

| Field | For a label |
|---|---|
| `text` | The label's text, exactly as the layout stores it. Only on labels. |
| `anchor` | `{ x, y }`, the point the label is placed at, in world µm. Only on labels. |
| `rotation` | Degrees counterclockwise, the label's own rotation combined with the placements above it. `0` when nothing turns it. Only on labels. |
| `magnification` | The label's own magnification combined with the placements above it. `1` when nothing scales it. Only on labels. |
| `bbox` | The anchor as a box with no size. |
| `width`, `height`, `area`, `perimeter` | `0`. |
| `vertexCount` | `1`, the anchor. |
| `points` | The anchor, as one x, y pair. |

With the panel's Select row on Cell or Auto, a click picks a placement of a
cell instead, and `kind` is `"instance"`. Its `cell` is the placed cell,
`path` ends at the placement, `level` is that step's index in `path` (1 is the
placement in the top cell), `bbox` is the placement's box (also given as a
four-corner polygon in `points`), and `instanceName` is the name the layout
gives it, when it has one. The layer fields name the shape the click landed
on, and `properties` are the reference's. Every `path` step also carries the
`box` its placement covers.

```js
element.addEventListener("gds-select", (event) => {
    const info = event.detail;
    if (info?.kind === "label") console.log(info.text, info.anchor);
    else if (info) console.log(info.area);
});
```

The drawn geometry has no record of which cell each polygon came from, so the
first click in a layout reads the layout's bytes again, in a Worker, and keeps
the result as a hierarchy rather than flattened. That first click takes about
as long as one parse of the file; every click after it is a lookup, a few
milliseconds even on the largest layouts below. The Worker that read the file
is then released, and the index moves to a second Worker that answers clicks,
so the memory reading took is not held. That Worker holds about 8 bytes per
vertex of each cell's own geometry, 8 bytes per polygon, 48 bytes per
placement record, where an array is one record however many copies it makes,
and 32 bytes per text label plus its text.
A cell placed many times is held once. It is released when its layout is
replaced or unloaded.

### Saved views on a page with several viewers

Both view methods are handed the viewer asking, which is the same surface
`connect` receives. A host serving one viewer can ignore it; a host serving
several needs it, or every viewer reads and writes one shared set and whichever
saves last overwrites the rest.

The default host keys its `localStorage` bucket per viewer, in this order: the
element's `id`, then its `src`, then -- for a page with a single viewer and
neither -- the one key it has always used. A viewer with none of the three has
nothing stable to key on, so its views last as long as the page does; give the
element an `id` to have them outlive it.

```html
<!-- two viewers, two sets of saved views, both still there tomorrow -->
<gds-lens id="before" src="rev-a.gds"></gds-lens>
<gds-lens id="after"  src="rev-b.gds"></gds-lens>
```

An embedder with a real document identity to key on -- a file path, a document
URI -- should implement `loadViews`/`saveViews` itself rather than inherit any
of that.

### Keyboard shortcuts

By default the viewer handles its own keys: H shows or hides the hierarchy, /
opens Find, M switches between Pan and Distance, and [ and ] step through
markers. The Keyboard Shortcuts button in the Display folder lists them.

A host that implements `shortcuts()` takes these five keys over. The viewer
stops handling them, and the host binds whatever keys it likes and calls
`runAction` for each. `shortcuts()` returns the rows to list for them, as
`{ label, keys, action }` with `keys` as display text (`"H"`, `"Ctrl+K D"`)
and `action` the `runAction` name the key runs. It is called at mount and each
time the dialog opens, so a rebinding shows up the next time. Call
`refreshShortcuts()` on the viewer surface after the user changes a binding to
ask again straight away.

The viewer's tooltips that name a key, such as the hierarchy button's, take
the key from the row with the matching `action`. A tooltip whose action no row
names leaves the key out, so a row without `action` is listed in the dialog but
named in no tooltip. The
dialog lists the viewer's fixed keys after the host's rows: Esc, Up, Down and
Enter in the find box, Alt and Shift while measuring, drag to pan and scroll to
zoom. The viewer keeps handling those.

Single-letter bindings must not fire while the user types in the find box.
`setKeyboardContext(active)` tells the host when they may: it is `true` while
the page has focus and the focused element is not a text field. The viewer
lives in a shadow root, so the host cannot work this out from
`document.activeElement`.

```js
window.gdsLensHost = {
    shortcuts: () => [
        { label: "Show or hide the hierarchy", keys: "Alt+H", action: "toggleHierarchy" },
        { label: "Find a cell or label", keys: "Ctrl+F", action: "focusFind" }
    ],
    setKeyboardContext(active) { keysEnabled = active; },
    connect(viewer) {
        window.addEventListener("keydown", (event) => {
            if (!keysEnabled) return;
            if (event.altKey && event.key === "h") viewer.runAction("toggleHierarchy");
            if (event.ctrlKey && event.key === "f") {
                event.preventDefault();
                viewer.runAction("focusFind");
            }
        });
    }
};
```

### Example: a custom host

```js
window.gdsLensHost = {
    async pickLyp() {
        const text = await fetch("/pdk/layers.lyp").then((r) => r.text());
        return { name: "layers.lyp", text };
    },
    isLightTheme: () => document.documentElement.dataset.theme === "light",
    connect(viewer) {
        myApp.on("layout", (bytes) => viewer.load(bytes));
    }
};
```

## Serve the files instead of bundling

If you would rather serve a payload than bundle one — for a smaller download
and a streaming WebAssembly compile — copy `dist/web/` and load its scripts in
order. The order matters: both must precede `gds-lens.js`, which reads them as
it starts.

```html
<script src="gds-lens-engine.js"></script>  <!-- the wasm module -->
<script src="gds-lens-host.js"></script>    <!-- the default ViewerHost -->
<script src="gds-lens.js"></script>         <!-- the element -->

<gds-lens src="chip.gds" style="width: 100%; height: 600px"></gds-lens>
```

### What each file is

The payload is six files, four of which are required:

| File | Status | What it is |
|---|---|---|
| `gds-lens.js` | required | The element, the viewer, and the control panel. This is the package. Load it last. |
| `gds-lens-engine.js` | required | gdstk's GDSII and OASIS reader and the WebGL2 renderer, compiled to WebAssembly. Defines the `createGdstkModule` global `gds-lens.js` looks for, which is why it goes first. The parse worker loads it too. |
| `gds-lens-engine.wasm` | required | The binary, fetched by `gds-lens-engine.js` from beside it. `inline-wasm` embeds it instead. |
| `gds-lens-worker.js` | required | The parse worker: reads and triangulates off the main thread so the canvas stays responsive. Fetched by the worker, never by your page. |
| `gds-lens-host.js` | optional | The default `ViewerHost`, described in [The ViewerHost interface](#the-viewerhost-interface). If you set `window.gdsLensHost` yourself before `gds-lens.js` runs, omit it. |
| `gds-lens.html` | optional | A working reference page. For the script order, read this file; there is no need to deploy it. |

Every name carries the package prefix because these get copied into someone
else's web root, where a bare `host.js` or `wasm-worker.js` is a likely
collision. Serve them from one directory, in the preceding order.

`dist/web/gds-lens.html` is a working page doing exactly this. Everything in the
payload must be on the same origin as the page: the WebAssembly binary and the
parse worker are both fetched relative to the scripts.

## Subpath exports

The parsers are pure JavaScript with no DOM and no WebAssembly, so they import
cleanly into Node, a worker, or an extension host. The package exposes the
following entry points:

| Import | Exports |
|---|---|
| `gds-lens` | `GdsLens`, and registers `<gds-lens>`. The bundled module — everything inlined |
| `gds-lens/parsers` | `parseMarkerFile`, `parseLyrdb`, `parseDrcAscii`, `sniffMarkerFormat`, `parsePointList`, `flattenMarkerModel` |
| `gds-lens/layout-bytes` | `decodeLayoutBytes`, `looksGzipped`, `gzipStoredSize` |
| `gds-lens/coord-parse` | `parseCoordinatePair` |
| `gds-lens/cell-search` | `rankCellMatches`, `cellPathToTarget` |
| `gds-lens/load-errors` | `describeLoadFailure`, `isOutOfMemory`, `describeDecodeFailure` |
| `gds-lens/hosts/browser` | `createBrowserHost` |
| `gds-lens/web/*` | The prebuilt payload, for hosts that serve files rather than bundle |
| `gds-lens/inline-wasm/*` | The same payload with the binary embedded, for hosts that cannot fetch |
| `gds-lens/esm/*` | The bundled module by path, if you would rather not rely on `.` |

TypeScript declarations ship for all of these.

### The three builds

`import "gds-lens"` gets you `dist/esm/`, and that is the right default. The
other two are there for cases it cannot cover. The following table compares
them:

| Property | `esm` | `web` | `inline-wasm` |
|---|---|---|---|
| How it arrives | `import "gds-lens"` | scripts you serve | scripts you serve |
| Files to serve | none | 4 (+2 optional) | 3 (+2 optional) |
| Bundler configuration | none | N/A | N/A |
| Total transfer, gzipped | 252 KB | 235 KB | 243 KB |
| Streaming WebAssembly compile | no | yes | no |
| Binary cached separately from the JS | no | yes | no |
| Sensitive to the page's encoding | no | no | yes |
| Needs `blob:` in `script-src` | yes | no | no |

**`esm`** is one file with everything inside it: the markup, the styles,
lil-gui, the default host, the WebAssembly binary, and the parse worker's whole
script. Nothing is fetched, so nothing has to be served or copied, and no
bundler needs configuring. It costs the streaming compile and about 17 KB over
the payload.

Both the main thread and the parse worker need Emscripten's module, and a
worker cannot share the main thread's copy. Rather than inline it twice —
which would add about 190 KB gzipped for nothing — it is inlined once as text
and loaded from a `blob:` URL by both. That is the one thing this build asks
of a page's CSP that the others do not: `blob:` in `script-src`, on top of
the `worker-src blob:` all three need.

**`web`** is the payload to serve if you can. `gds-lens-engine.js` fetches
`gds-lens-engine.wasm` from beside it, so serve the two together; the binary
compiles as it streams and is cached on its own.

**`inline-wasm`** is `web` with the binary embedded in `gds-lens-engine.js`, for
hosts that cannot fetch a file next to their own scripts — a VS Code webview
cannot, from a Worker or from the main thread. Nothing else differs.

On that last row: `inline-wasm` embeds the binary as a raw string, so
`gds-lens-engine.js` has to be *decoded* as UTF-8 or it is corrupted, and the module
then fails with a `WebAssembly.instantiate()` error about section lengths that
says nothing about the cause. Either `Content-Type: text/javascript;
charset=utf-8` or `<meta charset="UTF-8">` on the page satisfies it; only the
absence of both breaks. That payload warns in the console when the document is
not UTF-8. `esm` escapes its non-ASCII, so it does not care.

### Compressed layouts

Gzip is handled for you: `<gds-lens src="chip.gds.gz">` works, and so does a
plain `.gds` that is secretly gzipped, because the format is decided by magic
number rather than by filename. Expansion happens in JavaScript rather than
inside the WebAssembly heap, which is where a second copy of the
file is most expensive, and it is capped at 2 GB.

The same decoder is exported if you want it separately — to check a file before
handing it over, say:

```js
import { decodeLayoutBytes } from "gds-lens/layout-bytes";

const result = await decodeLayoutBytes(new Uint8Array(await file.arrayBuffer()));
if (result.ok) await viewer.load(result.bytes);
else console.error(result.reason);   // "too-large" | "corrupt"
```

## Limits

Parsing, flattening, and triangulating all happen inside a 32-bit WebAssembly
module, so what the engine builds from a layout has to fit in one 4 GB address
space. The file itself is staged outside it. Shapes are kept as integer
database units, 8 bytes a point, from the moment they are read, so the engine
never holds the file's shapes as library objects. Three cases bound what fits:

- **Distinct geometry is the expensive case**. Every polygon outside an
  instanced cell is stored and triangulated, so the cost follows vertex count.
  At the parse's peak a flat rectangle costs about 56 bytes when the design is
  spread over several layers, and about 110 bytes when one layer holds nearly
  all of it, since a layer is triangulated in one piece. A flat 40-vertex curve
  costs about 540 bytes. 20 million flat rectangles on 12 layers peak at 1.1 GB.
- **Instanced cells are cheap**. A cell is instanced when its flattened copies
  would add more than 250,000 points, so a cell placed many times costs a
  transform per placement rather than a copy. 100 cells of 40 rectangles load
  at 20 million placements, which is 820 million polygons once flattened.
- **Files are capped at 2 GB**, after any gzip is expanded. That is about 33
  million flat rectangles, which the engine can hold. At that size the larger
  cost is outside it: the typed arrays the engine hands back, about 116 bytes a
  rectangle, and the GPU buffers they are uploaded to. A load that large needs
  several gigabytes of memory on the machine.

Past the engine's limit the module aborts, and the viewer turns the error into
an explanation rather than an engine string.

[Selecting a shape](#selecting-a-shape) runs in Workers of its own, each with
its own 4 GB, so it does not lower these limits. Reading the file for it peaks
at about 100 bytes a flat rectangle, 1.9 GB for 20 million, and is released
once read. What the Worker that answers clicks holds follows the file rather
than the flattened design: about 650 MB for 10 million flat rectangles, 950 MB
for 2.3 million 40-vertex curves, and 1.4 GB for the 20 million placements,
which it keeps as placement records rather than copies.
