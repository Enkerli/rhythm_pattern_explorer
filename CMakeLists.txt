cmake_minimum_required(VERSION 3.22)
project(Serpe VERSION 1.1.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)

# ── Suite foundation (enkerli-juce submodule): JUCE resolution + archetypes ──
# enkerli-juce is a git submodule — a plain `git clone` leaves it empty and
# the include below then fails with a cryptic "Unknown CMake command".
# Initialize it automatically so fresh clones just work.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/enkerli-juce/cmake/EnkerliPlugin.cmake")
    find_package(Git QUIET)
    if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
        message(STATUS "enkerli-juce submodule is empty — running git submodule update --init")
        execute_process(COMMAND "${GIT_EXECUTABLE}" submodule update --init enkerli-juce
                        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                        RESULT_VARIABLE _submod_rc)
    endif()
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/enkerli-juce/cmake/EnkerliPlugin.cmake")
        message(FATAL_ERROR "enkerli-juce submodule missing. Run: git submodule update --init")
    endif()
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/enkerli-juce/cmake/EnkerliPlugin.cmake")
enkerli_resolve_juce()

# Per-machine signing override (gitignored). The Apple team is account- and
# machine-specific, so it is NOT committed — pinning the wrong one here makes
# Xcode show "unknown account". Without an override, Xcode auto-fills the
# machine's default account. To pin a team, copy signing.local.cmake.example to
# signing.local.cmake and set it there. Must precede enkerli_add_*_plugin so the
# Xcode attribute reaches every target (SharedCode, Standalone, AUv3, install).
include("${CMAKE_CURRENT_SOURCE_DIR}/signing.local.cmake" OPTIONAL)

# ── Plugin (midi_effect / aumi archetype) ───────────────────────────────────
# Identity is load-bearing: PLUGIN_CODE RPEd, manufacturer Enke, bundle
# com.enkerli.serpe — installed hosts key saved sessions on these. The
# archetype would lowercase the bundle id, so it is passed explicitly.
enkerli_add_midi_effect_plugin(Serpe
    PLUGIN_CODE RPEd
    BUNDLE_ID   "com.enkerli.serpe"
    VERSION     "${PROJECT_VERSION}"
    DESCRIPTION "Mathematical rhythm pattern generator and analyzer"
    # macOS .icns / desktop hosts need the corners baked in (JUCE does NOT round
    # them), so point ICON_BIG at the rounded master — matches PitchFold and the
    # rest of the suite. (The full-bleed/-dark/-tinted masters stay in Assets/icon
    # for the iPadOS-26 AUv3 per-appex asset catalog — Any/Dark/Tinted — which is
    # a separate iOS-packaging task; see DESIGN_HANDOFF §7.)
    ICON_BIG    "${CMAKE_SOURCE_DIR}/Assets/icon/serpe-1024.png"
)

# The existing sources include <JuceHeader.h> (Projucer style); generate it so
# they compile unchanged under CMake.
juce_generate_juce_header(Serpe)

add_compile_options($<$<CXX_COMPILER_ID:GNU,Clang>:-finput-charset=UTF-8>)

# ── Sources (UI is now the React WebView editor; the native PluginEditor is
#    retired — kept on disk as attic but no longer compiled) ──
target_sources(Serpe PRIVATE
    Source/Core/PatternEngine.cpp
    Source/Core/PatternUtils.cpp
    Source/Core/QuantizationEngine.cpp
    Source/Core/UPIParser.cpp
    Source/Core/ProgressiveTransformState.cpp
    Source/Core/AccentSequence.cpp
    Source/Core/PolyParser.cpp
    Source/Managers/PresetManager.cpp
    Source/Managers/SceneManager.cpp
    Source/Platform/PluginProcessor.cpp
    Source/WebUI/SerpeEditor.cpp
    Source/WebUI/EditorFactory.cpp
    # Header-only — listed so they show in the Xcode navigator
    Source/Core/PatternEngine.h
    Source/Core/PatternUtils.h
    Source/Core/QuantizationEngine.h
    Source/Core/UPIParser.h
    Source/Core/AccentSequence.h
    Source/Core/PolyParser.h
    Source/Core/PolyClock.h
    Source/Managers/PresetManager.h
    Source/Managers/SceneManager.h
    Source/Platform/PluginProcessor.h
    Source/WebUI/SerpeEditor.h
    Source/Takes/HitMemory.h
    Source/Takes/TakeWriter.h
    Source/Platform/PlatformSpecific.h
    Source/Platform/DebugConfig.h
)

target_include_directories(Serpe PRIVATE
    Source Source/Core Source/Managers Source/Platform Source/WebUI)

# ── WebUI: bundle the React app (esbuild) and embed it as binary data ─────────
# esbuild produces a SINGLE output (bundle.js) into the build tree; CSS and the
# icon are inlined into it (--loader:.css=text / .svg=dataurl). index.html is a
# static source consumed directly. One generated output + static inputs avoids
# the Xcode build-graph cycle that multi-output custom commands trigger.
#
# The WebUI *source* lives in the mtilt-suite monorepo (apps/serpe) — single
# source shared with the standalone webapp; only the C++ editor (SerpeEditor.*)
# stays here in Source/WebUI. Default to the maintainer's sibling checkout; if
# your layout differs, set SERPE_WEBUI_DIR in webui.local.cmake (gitignored).
# esbuild + react resolve from the monorepo's hoisted node_modules, so the
# monorepo must be checked out and `npm install`ed for the plugin build.
set(SERPE_WEBUI_DIR "${CMAKE_SOURCE_DIR}/../mtilt-suite/apps/serpe"
    CACHE PATH "Path to the Serpe WebUI source (mtilt-suite/apps/serpe)")
include("${CMAKE_CURRENT_SOURCE_DIR}/webui.local.cmake" OPTIONAL)
# The default above assumes mtilt-suite is a SIBLING checkout. Before failing,
# probe the other supported layouts: this repo nested INSIDE the monorepo
# (…/mtilt-suite/Serpe), a sibling still named music-suite (the folder's
# name before the rename), and an MTILT_SUITE or MUSIC_SUITE environment variable
# pointing at the monorepo checkout. webui.local.cmake still wins when present.
if(NOT EXISTS "${SERPE_WEBUI_DIR}/main.jsx")
    foreach(_webui_cand "${CMAKE_SOURCE_DIR}/../apps/serpe" "${CMAKE_SOURCE_DIR}/../music-suite/apps/serpe"
            "$ENV{MTILT_SUITE}/apps/serpe" "$ENV{MUSIC_SUITE}/apps/serpe")
        if(EXISTS "${_webui_cand}/main.jsx")
            set(SERPE_WEBUI_DIR "${_webui_cand}" CACHE PATH
                "Path to the Serpe WebUI source (mtilt-suite/apps/serpe)" FORCE)
            message(STATUS "Serpe WebUI: found at ${_webui_cand}")
            break()
        endif()
    endforeach()
endif()
set(WEBUI_DIR   "${SERPE_WEBUI_DIR}")
set(WEBUI_BUILD "${CMAKE_CURRENT_BINARY_DIR}/webui")

if(NOT EXISTS "${WEBUI_DIR}/main.jsx")
    message(FATAL_ERROR
        "Serpe WebUI source not found at ${WEBUI_DIR}. The WebUI now lives in the "
        "mtilt-suite monorepo (apps/serpe). Check out mtilt-suite next to this repo, "
        "or set SERPE_WEBUI_DIR in webui.local.cmake, or export MTILT_SUITE=/path/to/the/checkout. Layouts probed automatically: sibling checkout (../mtilt-suite or ../music-suite) and this repo nested inside the monorepo (../apps/serpe) (see webui.local.cmake.example).")
endif()

find_program(NPXCMD npx)
if(NPXCMD)
    # The app's own files...
    file(GLOB_RECURSE WEBUI_SRC CONFIGURE_DEPENDS
        "${WEBUI_DIR}/main.jsx" "${WEBUI_DIR}/*.js"
        "${WEBUI_DIR}/engine/*.js" "${WEBUI_DIR}/styles/*.css" "${WEBUI_DIR}/assets/*.svg")

    # ...AND the monorepo packages it imports. esbuild runs with
    # --conditions=source, so @enkerli/upi and friends resolve to their SOURCE,
    # which means packages/*/src is genuinely an input to this bundle.
    #
    # Listing only ${WEBUI_DIR} let the bundle go stale silently: on 2026-07-29
    # packages/upi/src/poly.js gained per-lane scene support, nothing under
    # apps/serpe changed, so esbuild never re-ran and the plugin shipped
    # tonight's C++ with the previous night's JS. The UI reported
    # "lane1: Unrecognised pattern" for a string the engine parses fine — a
    # display disagreeing with the engine, which is the worst way to be wrong.
    #
    # CONFIGURE_DEPENDS so a NEW file in either place is picked up too: a plain
    # GLOB is evaluated once at configure time and would miss it.
    get_filename_component(_suite_root "${WEBUI_DIR}/../.." ABSOLUTE)
    if(EXISTS "${_suite_root}/packages")
        file(GLOB_RECURSE WEBUI_PKG_SRC CONFIGURE_DEPENDS "${_suite_root}/packages/*/src/*.js")
        list(APPEND WEBUI_SRC ${WEBUI_PKG_SRC})
        list(LENGTH WEBUI_PKG_SRC _n_pkg)
        message(STATUS "Serpe WebUI: watching ${_n_pkg} monorepo package sources for rebuilds")
    else()
        message(WARNING
            "Serpe WebUI: no packages/ found at ${_suite_root} — the bundle will NOT rebuild "
            "when @enkerli/* sources change, so it can silently ship stale JS.")
    endif()
    add_custom_command(
        OUTPUT  "${WEBUI_BUILD}/bundle.js"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WEBUI_BUILD}"
        # Build tag, written now so it reflects THIS bundle (see the script).
        COMMAND "${CMAKE_COMMAND}" -DOUT=${WEBUI_BUILD}/build-tag.js
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/write-build-tag.cmake"
        COMMAND "${NPXCMD}" esbuild "${WEBUI_DIR}/main.jsx"
                    --bundle --conditions=source "--inject:${WEBUI_DIR}/react-globals.js"
                    "--inject:${WEBUI_BUILD}/build-tag.js"
                    --loader:.css=text --loader:.svg=dataurl
                    "--banner:js=/*! Bundles WEBMIDI.js (c) Jean-Philippe Cote, Apache-2.0, https://webmidijs.org - see @enkerli/webmidi/THIRD_PARTY_LICENSES.md */"
                    "--define:process.env.NODE_ENV=\"production\"" --minify
                    "--outfile=${WEBUI_BUILD}/bundle.js"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/write-build-tag.cmake" ${WEBUI_SRC}
        WORKING_DIRECTORY "${WEBUI_DIR}"
        COMMENT "Bundling Serpe WebUI with esbuild"
        VERBATIM)
    add_custom_target(SerpeWebUIBundle DEPENDS "${WEBUI_BUILD}/bundle.js")
else()
    message(WARNING "npx not found — Serpe WebUI bundle.js must be pre-built at ${WEBUI_BUILD}/bundle.js")
endif()

juce_add_binary_data(SerpeWebUI
    HEADER_NAME BinaryDataWebUI.h
    NAMESPACE   BinaryData
    SOURCES
        "${WEBUI_DIR}/index.html"
        "${WEBUI_BUILD}/bundle.js")
if(NPXCMD)
    add_dependencies(SerpeWebUI SerpeWebUIBundle)
endif()
target_link_libraries(Serpe PRIVATE SerpeWebUI)

# PlatformSpecific.h requires exactly one of these (the .jucer set SERPE_DESKTOP).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_compile_definitions(Serpe PRIVATE SERPE_IPAD=1)

    # ── iPadOS-26 AUv3 icon (see Documentation/ICON_iPadOS26.md) ─────────────
    # On iPadOS 26 the appex icon must come from a COMPILED asset catalog with
    # Any/Dark/Tinted appearances. JUCE already generates a single-appearance
    # AppIcon.appiconset (from ICON_BIG) into each format target's JuceLibraryCode
    # Images.xcassets, and actool runs on THAT catalog — so we can't just add a
    # second catalog (actool then can't find our appicon, and merging two
    # catalogs is fragile). Instead, after juceaide has generated JUCE's catalog,
    # overwrite its AppIcon.appiconset with our appearance version (same name, so
    # the default ASSETCATALOG_COMPILER_APPICON_NAME=AppIcon still applies and
    # there is exactly ONE catalog with ONE AppIcon). Re-applied every configure,
    # so it survives JUCE regenerating the catalog. Source of truth:
    # Assets/Serpe.xcassets/SerpeAppIcon.appiconset.
    set(_serpe_appicon_src "${CMAKE_SOURCE_DIR}/Assets/Serpe.xcassets/SerpeAppIcon.appiconset")
    foreach(_fmt Serpe_AUv3 Serpe_Standalone)
        set(_juce_appiconset
            "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}_artefacts/JuceLibraryCode/${_fmt}/Images.xcassets/AppIcon.appiconset")
        if(EXISTS "${_juce_appiconset}")
            file(REMOVE_RECURSE "${_juce_appiconset}")
            file(COPY "${_serpe_appicon_src}/" DESTINATION "${_juce_appiconset}")
            message(STATUS "Serpe: installed appearance AppIcon for ${_fmt}")
        else()
            message(WARNING "Serpe: ${_fmt} appiconset not found at ${_juce_appiconset}; "
                            "AUv3 appearance icon not installed (reconfigure after the first generate).")
        endif()
    endforeach()
else()
    target_compile_definitions(Serpe PRIVATE SERPE_DESKTOP=1)
endif()

target_link_libraries(Serpe
    PRIVATE
        juce::juce_audio_utils
        juce::juce_audio_plugin_client
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
)

# ── Conformance test (re-homed from the .jucer post-build) ───────────────────
# Locks the plugin's numeric notation to the suite vectors. Encode/display side
# (PatternUtils); links juce_core only. `ctest` runs it; CMake also wires it as
# a post-build step on the plugin so a normal build surfaces drift.
#
# Host-only: it is a console app that runs on the build machine. On an iOS build
# the binary targets the device, so neither the POST_BUILD run nor ctest can
# execute it on the macOS host — guard the whole block to non-iOS builds.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    enable_testing()
    # `*N` growth: the engine's generated material against the JS reference's.
    juce_add_console_app(serpe_lengthening_conformance PRODUCT_NAME "serpe_lengthening_conformance")
    target_sources(serpe_lengthening_conformance PRIVATE
        Source/Tests/LengtheningConformanceTests.cpp
        Source/Core/PatternUtils.cpp)
    target_compile_definitions(serpe_lengthening_conformance PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_lengthening_conformance)
    target_include_directories(serpe_lengthening_conformance PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_lengthening_conformance
        PRIVATE
            juce::juce_core
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)

    # `%N` / `+N` rotation: the engine's offsets against the JS reference's.
    # Needs UPIParser (to recognise the notation) AND PatternEngine (which owns
    # the offset) — the split between those two is exactly what the parser
    # probe got wrong for a year, so the test drives both.
    juce_add_console_app(serpe_progressive_offset_conformance PRODUCT_NAME "serpe_progressive_offset_conformance")
    target_sources(serpe_progressive_offset_conformance PRIVATE
        Source/Tests/ProgressiveOffsetConformanceTests.cpp
        Source/Core/UPIParser.cpp
        Source/Core/ProgressiveTransformState.cpp
        Source/Core/PatternEngine.cpp
        Source/Core/PatternUtils.cpp
        Source/Core/QuantizationEngine.cpp)
    target_compile_definitions(serpe_progressive_offset_conformance PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_progressive_offset_conformance)
    target_include_directories(serpe_progressive_offset_conformance PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_progressive_offset_conformance
        PRIVATE
            juce::juce_core
            # ProgressiveTransformState saves/restores through a juce::ValueTree.
            juce::juce_data_structures
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)
    add_test(NAME progressive_offset_conformance COMMAND serpe_progressive_offset_conformance)

    juce_add_console_app(serpe_conformance PRODUCT_NAME "serpe_conformance")
    target_sources(serpe_conformance PRIVATE
        Source/Tests/RhythmConformanceTests.cpp
        Source/Core/PatternUtils.cpp)
    # The conformance app needs no networking; disable curl (juce_core defaults
    # it on for Linux and would otherwise need libcurl linked — undefined refs).
    target_compile_definitions(serpe_conformance PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_conformance)
    target_include_directories(serpe_conformance PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_conformance
        PRIVATE
            juce::juce_core
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)
    add_test(NAME rhythm_conformance COMMAND serpe_conformance)

    add_custom_command(TARGET Serpe POST_BUILD
        COMMAND serpe_conformance
        COMMENT "Rhythm codec conformance (suite-wide leftmost-LSB vectors)")

    # ── Parser probe: print what UPIParser returns for a list of inputs ──────
    # Diagnostic, not a pass/fail test — it exists because "weird result" bug
    # reports could not be diagnosed by reading the parser from outside.
    juce_add_console_app(serpe_parser_probe PRODUCT_NAME "serpe_parser_probe")
    target_sources(serpe_parser_probe PRIVATE
        Source/Tests/ParserProbe.cpp
        Source/Core/UPIParser.cpp
        Source/Core/ProgressiveTransformState.cpp
        Source/Core/PatternEngine.cpp
        Source/Core/PatternUtils.cpp
        Source/Core/QuantizationEngine.cpp)
    target_compile_definitions(serpe_parser_probe PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_parser_probe)
    target_include_directories(serpe_parser_probe PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_parser_probe
        PRIVATE
            juce::juce_core
            # ProgressiveTransformState saves/restores through a juce::ValueTree,
            # which lives in juce_data_structures. The probe never calls those two
            # methods, but it compiles the header that declares them.
            juce::juce_data_structures
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)

    # ── Headless dataflow probe (mtilt-suite docs/DATAFLOW_AUDIT.md) ─────────
    # Drives the REAL processor offline and writes a trace + the MIDI it made,
    # the way Vane's RenderProbe turns a subjective report into numbers. Links
    # the plugin's shared-code target, so it exercises the same code the DAW
    # loads — not a reimplementation of it.
    # ── Headless dataflow probe (mtilt-suite docs/DATAFLOW_AUDIT.md) ─────────
    # Compiles the ENGINE sources with JUCE_WEB_BROWSER=0. That flag is what
    # guards juce_gui_extra's GTK/WebKit includes on Linux
    # ((JUCE_LINUX || JUCE_BSD) && JUCE_WEB_BROWSER), so with it off the probe
    # builds on a runner with no webkit2gtk dev packages — the thing that broke
    # CI when the probe linked the plugin's shared code and inherited the editor.
    #
    # This only works because createEditor() moved to Source/WebUI/EditorFactory.cpp:
    # while it lived in PluginProcessor.cpp the engine included SerpeEditor.h, which
    # uses WebBrowserComponent, and no flag could have compiled that away.
    #
    # juce_audio_processors_headless would be the tidier dependency, but it does
    # not ship AudioProcessorValueTreeState and this processor is built on it.
    #
    # It compiles the same processor the DAW loads rather than linking a prebuilt
    # copy of it: the plugin's shared code is built against the full modules, and
    # mixing the two variants in one link is what the headless module exists to
    # avoid. The sources are the plugin's own, so there is no second engine to
    # drift — only a second compilation of it.
    #
    # createEditor() is supplied by the probe itself (see DataflowProbe.cpp); the
    # plugin gets the real one from Source/WebUI/EditorFactory.cpp.
    juce_add_console_app(serpe_dataflow_probe PRODUCT_NAME "serpe_dataflow_probe")
    target_sources(serpe_dataflow_probe PRIVATE
        Source/Tests/DataflowProbe.cpp
        Source/Platform/PluginProcessor.cpp
        Source/Core/PatternEngine.cpp
        Source/Core/PatternUtils.cpp
        Source/Core/QuantizationEngine.cpp
        Source/Core/UPIParser.cpp
        Source/Core/ProgressiveTransformState.cpp
        Source/Core/AccentSequence.cpp
        Source/Core/PolyParser.cpp
        Source/Managers/PresetManager.cpp
        Source/Managers/SceneManager.cpp)
    target_compile_definitions(serpe_dataflow_probe PRIVATE
        JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 SERPE_DESKTOP=1
        JucePlugin_Name="Serpe" JucePlugin_IsSynth=0 JucePlugin_IsMidiEffect=1
        JucePlugin_WantsMidiInput=1 JucePlugin_ProducesMidiOutput=1)
    juce_generate_juce_header(serpe_dataflow_probe)
    target_include_directories(serpe_dataflow_probe PRIVATE Source/Core Source/Platform Source/Managers)
    target_link_libraries(serpe_dataflow_probe PRIVATE
        juce::juce_audio_processors
        juce::juce_audio_basics
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    # ── Poly precedence ('/' binds loosest) ─────────────────────────────────
    juce_add_console_app(serpe_poly_precedence PRODUCT_NAME "serpe_poly_precedence")
    target_sources(serpe_poly_precedence PRIVATE Source/Tests/PolyPrecedenceTests.cpp
        Source/Core/PolyParser.cpp Source/Core/UPIParser.cpp Source/Core/PatternEngine.cpp
        Source/Core/ProgressiveTransformState.cpp
        Source/Core/PatternUtils.cpp Source/Core/QuantizationEngine.cpp
        Source/Managers/SceneManager.cpp)
    target_compile_definitions(serpe_poly_precedence PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_poly_precedence)
    target_include_directories(serpe_poly_precedence PRIVATE Source/Core Source/Managers Source/Tests)
    target_link_libraries(serpe_poly_precedence PRIVATE juce::juce_core juce::juce_data_structures
        juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    # ── Microtiming conformance (mtilt-suite docs/SERPE_RECOVERY.md) ─────────
    # Locks Microtiming.h to the webapp's microtiming.js, vector for vector —
    # push/pull is felt, and a plugin that leans differently from the browser
    # is a bug nobody can describe. Header-only + no JUCE deps beyond core.
    juce_add_console_app(serpe_microtiming_conformance PRODUCT_NAME "serpe_microtiming_conformance")
    target_sources(serpe_microtiming_conformance PRIVATE
        Source/Tests/MicrotimingConformanceTests.cpp)
    target_compile_definitions(serpe_microtiming_conformance PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_microtiming_conformance)
    target_include_directories(serpe_microtiming_conformance PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_microtiming_conformance
        PRIVATE
            juce::juce_core
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)

    # ── Poly-lane conformance (mtilt-suite docs/SERPE_POLY.md §8 milestone 1) ──
    # Locks PolyParser (lane splitting, labels, offsets, lcm) to the same
    # vectors the webapp's parsePolyUPI is tested against. PolyParser calls
    # UPIParser::parse() per lane, so this app needs the full mono parser
    # and its dependencies, not just PatternUtils.
    juce_add_console_app(serpe_poly_conformance PRODUCT_NAME "serpe_poly_conformance")
    target_sources(serpe_poly_conformance PRIVATE
        Source/Tests/PolyConformanceTests.cpp
        Source/Core/PolyParser.cpp
        Source/Core/UPIParser.cpp
        Source/Core/ProgressiveTransformState.cpp
        Source/Core/PatternEngine.cpp
        Source/Core/PatternUtils.cpp
        Source/Core/QuantizationEngine.cpp)
    target_compile_definitions(serpe_poly_conformance PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_poly_conformance)
    target_include_directories(serpe_poly_conformance PRIVATE Source/Core Source/Tests)
    target_link_libraries(serpe_poly_conformance
        PRIVATE
            juce::juce_core
            # As for serpe_parser_probe: ProgressiveTransformState's save/restore
            # go through a juce::ValueTree, which lives in juce_data_structures.
            juce::juce_data_structures
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)
    add_test(NAME poly_conformance COMMAND serpe_poly_conformance)

    # ── Keep (music-suite docs/SERPE_KEEP.md) ────────────────────────────────
    # The hit memory the engine writes on the audio thread (no torn entries
    # under a live writer) and the writer that puts a take's files where the
    # suite looks (names checked, nothing replaced). Header-only, juce_core.
    juce_add_console_app(serpe_keep_tests PRODUCT_NAME "serpe_keep_tests")
    target_sources(serpe_keep_tests PRIVATE Source/Tests/KeepTests.cpp)
    target_compile_definitions(serpe_keep_tests PRIVATE JUCE_USE_CURL=0)
    juce_generate_juce_header(serpe_keep_tests)
    target_include_directories(serpe_keep_tests PRIVATE Source/Takes Source/Tests)
    target_link_libraries(serpe_keep_tests
        PRIVATE
            juce::juce_core
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)
    add_test(NAME keep_tests COMMAND serpe_keep_tests)

    add_custom_command(TARGET Serpe POST_BUILD
        COMMAND serpe_keep_tests
        COMMENT "Keep: hit memory and take writer")

    add_custom_command(TARGET Serpe POST_BUILD
        COMMAND serpe_poly_conformance
        COMMENT "Poly-lane conformance (lane splitting/offsets/lcm vs the webapp)")

endif()
