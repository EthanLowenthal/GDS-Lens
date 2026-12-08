# Builds gdstk + the qhull_r subset it needs + this project's renderer into an
# Emscripten module (gds-lens-engine.js). Must be configured with `emcmake
# cmake`. The CMake target keeps the name gdstk_wasm; only the emitted files
# carry the package prefix (see OUTPUT_NAME at the bottom).
#
# Two variants come out of this one file, selected by GDS_LENS_INLINE_WASM:
# see the note on that option below. Configure each into its own build tree
# (src/wasm/build/web and src/wasm/build/inline) -- they differ only in link
# flags, but CMake caches those, so sharing a tree would silently keep
# whichever was configured first.
#
# gdstk's own CMakeLists.txt isn't reused here: it pulls in zlib/Qhull via
# find_package(), which assumes native installs (e.g. Homebrew) that aren't
# wasm32 binaries. Compiling gdstk's and qhull's sources directly into this
# target instead gives full control over the cross-compiled flags, and lets
# zlib come from Emscripten's built-in port (-sUSE_ZLIB=1) instead of a real
# system library.

cmake_minimum_required(VERSION 3.26)
project(gdstk_wasm LANGUAGES CXX C)

if(NOT EMSCRIPTEN)
    message(FATAL_ERROR "Configure this project with `emcmake cmake` (Emscripten not detected).")
endif()

# gdstk itself only requires C++11, but embind (used by renderer.cpp to export
# the module's API) needs C++17+; compiling everything at C++17 is fine since
# it's a superset.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)

# OFF (the default) emits gds-lens-engine.js plus a sibling
# gds-lens-engine.wasm, which the JS fetches.
#
# ON embeds the binary inside the JS instead (-sSINGLE_FILE), for hosts that
# cannot fetch it: a VS Code webview cannot reach its own asset URLs, neither
# from inside a Worker nor from the main thread. That costs streaming
# compilation and the separate cache entry, and makes the .js
# encoding-sensitive (see the note further down), so it is opt-in.
option(GDS_LENS_INLINE_WASM
    "Embed the .wasm binary inside gds-lens-engine.js instead of fetching it" OFF)

# ON emits an ES module (gds-lens-engine.mjs, `export default createGdstkModule`)
# rather than a classic script defining a global. That is what lets the whole
# viewer be bundled into a single ESM file a consumer can `import` with no
# build configuration and no sibling files to serve -- the factory becomes a
# normal import instead of something the page has to have loaded first.
#
# Implies the inline binary: the point of this variant is that nothing has to
# be fetched, so a separate .wasm would defeat it.
option(GDS_LENS_ESM
    "Emit an ES module (.mjs) exporting the factory, with the binary inlined" OFF)

set(GDSTK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/gdstk")
set(QHULL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/qhull")
# Header-only (mapbox/earcut.hpp); nothing to compile, just an include path.
set(EARCUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/earcut")

set(GDSTK_SOURCES
    "${GDSTK_DIR}/src/cell.cpp"
    "${GDSTK_DIR}/src/clipper_tools.cpp"
    "${GDSTK_DIR}/src/curve.cpp"
    "${GDSTK_DIR}/src/flexpath.cpp"
    "${GDSTK_DIR}/src/gdsii.cpp"
    "${GDSTK_DIR}/src/label.cpp"
    "${GDSTK_DIR}/src/layername.cpp"
    "${GDSTK_DIR}/src/library.cpp"
    "${GDSTK_DIR}/src/oasis.cpp"
    "${GDSTK_DIR}/src/polygon.cpp"
    "${GDSTK_DIR}/src/property.cpp"
    "${GDSTK_DIR}/src/raithdata.cpp"
    "${GDSTK_DIR}/src/rawcell.cpp"
    "${GDSTK_DIR}/src/reference.cpp"
    "${GDSTK_DIR}/src/repetition.cpp"
    "${GDSTK_DIR}/src/robustpath.cpp"
    "${GDSTK_DIR}/src/style.cpp"
    "${GDSTK_DIR}/src/utils.cpp"
    "${GDSTK_DIR}/external/clipper/clipper.cpp")

# gdstk's GDSII reader attaches PROPATTR/PROPVALUE pairs to polygons, paths,
# references and labels, and drops the ones a structure or the library itself
# carries. The viewer shows those too, so library.cpp is compiled from an
# edited copy in the build tree; the submodule is left as upstream has it.
#
# The edit tracks whether the reader is inside an element, so a property on an
# element gdstk skips (a NODE, or a shape its layer filter dropped) is not
# mistaken for the cell's. Each anchor must match exactly once, so a gdstk
# update that moves the code fails the configure instead of silently reading
# fewer properties.
function(gds_lens_edit_source text anchor replacement out_var)
    string(FIND "${text}" "${anchor}" first)
    string(FIND "${text}" "${anchor}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "gdstk's library.cpp changed: an edit no longer applies. "
                            "Anchor:\n${anchor}")
    endif()
    string(REPLACE "${anchor}" "${replacement}" text "${text}")
    set(${out_var} "${text}" PARENT_SCOPE)
endfunction()

set(GDSTK_LIBRARY_SOURCE "${GDSTK_DIR}/src/library.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GDSTK_LIBRARY_SOURCE}")
file(READ "${GDSTK_LIBRARY_SOURCE}" gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[    int16_t key = 0;
]=]
[=[    int16_t key = 0;
    bool gds_lens_in_element = false;
]=]
    gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[        // putchar('\n');
]=]
[=[        // putchar('\n');

        switch ((GdsiiRecord)buffer[2]) {
            case GdsiiRecord::BOUNDARY:
            case GdsiiRecord::PATH:
            case GdsiiRecord::SREF:
            case GdsiiRecord::AREF:
            case GdsiiRecord::TEXT:
            case GdsiiRecord::NODE:
            case GdsiiRecord::BOX:
                gds_lens_in_element = true;
                break;
            case GdsiiRecord::ENDEL:
            case GdsiiRecord::ENDSTR:
                gds_lens_in_element = false;
                break;
            default:
                break;
        }
]=]
    gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[                } else if (label) {
                    set_gds_property(label->properties, key, str, data_length);
                }
]=]
[=[                } else if (label) {
                    set_gds_property(label->properties, key, str, data_length);
                } else if (!gds_lens_in_element) {
                    set_gds_property(cell ? cell->properties : library.properties, key, str, data_length);
                }
]=]
    gdstk_library_text)
# The readers also hand each polygon to the shape store as they read it,
# rather than adding it to its cell (see layout_reader.hpp for why). They
# reach the store through layout_reader::g_active_sink, which only
# layout_reader::read_layout sets: with it unset, the readers behave exactly as
# upstream's. As above, each anchor must match exactly (the OASIS one, once per
# shape record), so an update that moves the code fails the configure.
function(gds_lens_edit_source_n text anchor replacement count out_var)
    string(LENGTH "${anchor}" anchor_length)
    set(rest "${text}")
    set(found 0)
    while(TRUE)
        string(FIND "${rest}" "${anchor}" at)
        if(at EQUAL -1)
            break()
        endif()
        math(EXPR found "${found} + 1")
        math(EXPR next "${at} + ${anchor_length}")
        string(SUBSTRING "${rest}" ${next} -1 rest)
    endwhile()
    if(NOT found EQUAL count)
        message(FATAL_ERROR "gdstk's library.cpp changed: the shape-store edit no longer applies "
                            "(expected ${count} matches, found ${found}). Anchor:\n${anchor}")
    endif()
    string(REPLACE "${anchor}" "${replacement}" text "${text}")
    set(${out_var} "${text}" PARENT_SCOPE)
endfunction()

gds_lens_edit_source("${gdstk_library_text}"
[=[#include <gdstk/vec.hpp>
]=]
[=[#include <gdstk/vec.hpp>

#include "layout_reader.hpp"
]=]
    gdstk_library_text)
# GDSII: the database unit, the scratch polygon at BOUNDARY/BOX, and at ENDEL
# the polygon stored, kept as a Polygon (it has properties), or dropped (a
# split parse's layer filter).
gds_lens_edit_source("${gdstk_library_text}"
[=[                library.precision = db_in_meters;
]=]
[=[                library.precision = db_in_meters;
                if (::layout_reader::g_active_sink) ::layout_reader::g_active_sink->set_factor(factor);
]=]
    gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[                polygon = (Polygon*)allocate_clear(sizeof(Polygon));
                if (cell) cell->polygon_array.append(polygon);
]=]
[=[                if (::layout_reader::g_active_sink) {
                    polygon = ::layout_reader::g_active_sink->begin(cell);
                    break;
                }
                polygon = (Polygon*)allocate_clear(sizeof(Polygon));
                if (cell) cell->polygon_array.append(polygon);
]=]
    gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[                    if (pa[0] == pa[pa.count - 1]) pa.count--;
]=]
[=[                    if (pa[0] == pa[pa.count - 1]) pa.count--;
                    if (::layout_reader::g_active_sink) {
                        ::layout_reader::ShapeSink* sink = ::layout_reader::g_active_sink;
                        if (shape_tags && !shape_tags->has_value(polygon->tag)) {
                            sink->discard();
                        } else if (polygon->properties) {
                            sink->promote();
                        } else {
                            sink->flush();
                        }
                        polygon = NULL;
                        path = NULL;
                        reference = NULL;
                        label = NULL;
                        break;
                    }
]=]
    gdstk_library_text)
# OASIS: the database unit; at the top of the record loop, a shape read by the
# previous record is stored once it is clear no PROPERTY record follows it, or
# kept as a Polygon for the properties to attach to; and the scratch polygon
# at each of the five shape records.
gds_lens_edit_source("${gdstk_library_text}"
[=[    if (tolerance <= 0) {
        tolerance = library.precision / library.unit;
    }

    uint64_t offset_table_flag]=]
[=[    if (tolerance <= 0) {
        tolerance = library.precision / library.unit;
    }
    if (::layout_reader::g_active_sink) ::layout_reader::g_active_sink->set_factor(factor);

    uint64_t offset_table_flag]=]
    gdstk_library_text)
gds_lens_edit_source("${gdstk_library_text}"
[=[        switch (record) {
            case OasisRecord::PAD:
]=]
[=[        if (::layout_reader::g_active_sink && ::layout_reader::g_active_sink->pending()) {
            if (record == OasisRecord::PROPERTY || record == OasisRecord::LAST_PROPERTY) {
                next_property = &::layout_reader::g_active_sink->promote()->properties;
            } else if (record != OasisRecord::PAD && record != OasisRecord::CBLOCK) {
                ::layout_reader::g_active_sink->flush();
            }
        }
        switch (record) {
            case OasisRecord::PAD:
]=]
    gdstk_library_text)
gds_lens_edit_source_n("${gdstk_library_text}"
[=[                Polygon* polygon = (Polygon*)allocate_clear(sizeof(Polygon));
                cell->polygon_array.append(polygon);
                next_property = &polygon->properties;
]=]
[=[                Polygon* polygon;
                if (::layout_reader::g_active_sink) {
                    polygon = ::layout_reader::g_active_sink->begin(cell);
                } else {
                    polygon = (Polygon*)allocate_clear(sizeof(Polygon));
                    cell->polygon_array.append(polygon);
                }
                next_property = &polygon->properties;
]=]
    5 gdstk_library_text)

# Written through a temporary so an unchanged edit keeps its timestamp and a
# re-configure does not recompile it.
set(GDSTK_LIBRARY_EDITED "${CMAKE_CURRENT_BINARY_DIR}/gdstk_library.cpp")
file(WRITE "${GDSTK_LIBRARY_EDITED}.tmp" "${gdstk_library_text}")
file(COPY_FILE "${GDSTK_LIBRARY_EDITED}.tmp" "${GDSTK_LIBRARY_EDITED}" ONLY_IF_DIFFERENT)
file(REMOVE "${GDSTK_LIBRARY_EDITED}.tmp")
list(REMOVE_ITEM GDSTK_SOURCES "${GDSTK_LIBRARY_SOURCE}")
list(APPEND GDSTK_SOURCES "${GDSTK_LIBRARY_EDITED}")

set(QHULL_SOURCES
    "${QHULL_DIR}/src/libqhull_r/geom2_r.c"
    "${QHULL_DIR}/src/libqhull_r/geom_r.c"
    "${QHULL_DIR}/src/libqhull_r/global_r.c"
    "${QHULL_DIR}/src/libqhull_r/io_r.c"
    "${QHULL_DIR}/src/libqhull_r/libqhull_r.c"
    "${QHULL_DIR}/src/libqhull_r/mem_r.c"
    "${QHULL_DIR}/src/libqhull_r/merge_r.c"
    "${QHULL_DIR}/src/libqhull_r/poly2_r.c"
    "${QHULL_DIR}/src/libqhull_r/poly_r.c"
    "${QHULL_DIR}/src/libqhull_r/qset_r.c"
    "${QHULL_DIR}/src/libqhull_r/random_r.c"
    "${QHULL_DIR}/src/libqhull_r/rboxlib_r.c"
    "${QHULL_DIR}/src/libqhull_r/stat_r.c"
    "${QHULL_DIR}/src/libqhull_r/user_r.c"
    "${QHULL_DIR}/src/libqhull_r/usermem_r.c"
    "${QHULL_DIR}/src/libqhull_r/userprintf_r.c"
    "${QHULL_DIR}/src/libqhull_r/userprintf_rbox_r.c")

add_executable(gdstk_wasm renderer.cpp layout_reader.cpp lyp_util.cpp fill_patterns.cpp
    netlist.cpp stroke_font.cpp kfactory_ports.cpp inspect.cpp property_json.cpp
    ${GDSTK_SOURCES} ${QHULL_SOURCES})

target_include_directories(gdstk_wasm PRIVATE
    # For gdstk_library.cpp, which is compiled from the build tree and
    # includes layout_reader.hpp.
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${GDSTK_DIR}/include"
    "${GDSTK_DIR}/external"
    "${QHULL_DIR}/src"
    "${EARCUT_DIR}/include")

set_source_files_properties(${QHULL_SOURCES} PROPERTIES LANGUAGE C)

# Absolute build paths otherwise end up inside the binary. There is no
# CMAKE_BUILD_TYPE here, so NDEBUG is never defined and assert() stays live in
# gdstk, earcut and libcxxabi -- each one embedding __FILE__, which at -O3 is
# still the full path of the machine that compiled it. Six of those shipped in
# the .wasm (and, embedded, in the inline payload's .js), carrying the
# developer's home directory to anyone who ran `strings` on the package.
#
# Rewriting the prefix rather than defining NDEBUG, deliberately: those asserts
# are worth keeping. This module parses untrusted layouts, and an assert turns a
# violated invariant into a clean abort() that load-errors.js already explains,
# instead of undefined behaviour on malformed input. This fixes the leak without
# changing what the code does -- and makes the binary reproducible across
# checkouts, which is a second thing worth having in a published artifact.
get_filename_component(GDS_LENS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

target_compile_options(gdstk_wasm PRIVATE
    -O3
    -Wno-unused-parameter
    -ffile-prefix-map=${GDS_LENS_ROOT}=/gds-lens
    -sUSE_ZLIB=1)

target_link_options(gdstk_wasm PRIVATE
    -O3
    --bind
    -sUSE_ZLIB=1
    -sUSE_WEBGL2=1
    -sMIN_WEBGL_VERSION=2
    -sMAX_WEBGL_VERSION=2
    -sFULL_ES3=1
    # MODULARIZE without EXPORT_ES6 produces a plain global factory function
    # (createGdstkModule), loadable from a classic <script> tag without
    # needing type="module" + CSP changes for ES imports. The esm variant
    # below adds EXPORT_ES6 on top, for the bundled build.
    -sMODULARIZE=1
    -sEXPORT_NAME=createGdstkModule
    -sALLOW_MEMORY_GROWTH=1
    # Emscripten caps growth at 2GB by default; a big flattened layout hits
    # that and dies with a bare "memory access out of bounds". 4GB is the most
    # a wasm32 module can address, so this is the ceiling -- past it, loads
    # fail with the explicit message wasm-worker.js produces.
    -sMAXIMUM_MEMORY=4294967296
    -sENVIRONMENT=web,node
    -sEXPORTED_RUNTIME_METHODS=FS,ccall,specialHTMLTargets
    -sNO_EXIT_RUNTIME=1
    # embind's invoker functions are normally generated via `new Function(...)`
    # (a JS string-eval), which needs CSP 'unsafe-eval' -- 'wasm-unsafe-eval'
    # only covers WebAssembly bytecode generation, not this. DYNAMIC_EXECUTION=0
    # makes embind use a slower but eval-free invocation path instead, so the
    # webview's CSP can omit 'unsafe-eval' entirely.
    -sDYNAMIC_EXECUTION=0
    # gdstk's GDSII record reader keeps a stack buffer sized for the largest
    # possible record (64KB); the default 64KB Emscripten stack isn't enough
    # headroom on top of the rest of the call chain.
    -sSTACK_SIZE=8388608)

if(GDS_LENS_ESM)
    target_link_options(gdstk_wasm PRIVATE -sEXPORT_ES6=1)
endif()

if(GDS_LENS_INLINE_WASM OR GDS_LENS_ESM)
    # Emscripten embeds the binary as a raw binary string, which is smaller
    # than base64 but makes the file encoding-sensitive: it must be decoded as
    # UTF-8 or the binary is corrupted, surfacing as a WebAssembly CompileError
    # about section lengths. Either a charset=utf-8 on the script's
    # Content-Type or a <meta charset="UTF-8"> on the page satisfies that, and
    # essentially every static host sends the former; gds-lens.js warns if it
    # sees neither.
    #
    # -sSINGLE_FILE_BINARY_ENCODE=0 switches to base64, which is pure ASCII and
    # immune to this, at +89KB raw / +50KB gzipped (measured). Not taken: that
    # is a 25% larger download for every consumer of this variant, to avoid a
    # misconfiguration that warns clearly and is fixed by one meta tag.
    target_link_options(gdstk_wasm PRIVATE -sSINGLE_FILE=1)
endif()

# .mjs for the ES module build so Node and every bundler treat it as one
# regardless of the nearest package.json's "type".
if(GDS_LENS_ESM)
    set(GDS_LENS_SUFFIX ".mjs")
else()
    set(GDS_LENS_SUFFIX ".js")
endif()

# Named for the package rather than for gdstk. These files get copied into a
# consumer's web root, often alongside their own assets, so every name in the
# payload is prefixed -- "gdstk_wasm.js" beside someone else's build output is
# asking for a collision. Emscripten bakes the .wasm filename into the .js, so
# setting OUTPUT_NAME moves both together. (The factory *global* stays
# createGdstkModule: it is distinctive enough not to clash, and it says what
# the module actually is.)
set_target_properties(gdstk_wasm PROPERTIES
    OUTPUT_NAME "gds-lens-engine"
    SUFFIX "${GDS_LENS_SUFFIX}")
