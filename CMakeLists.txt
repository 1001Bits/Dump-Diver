cmake_minimum_required(VERSION 3.24)
project(DumpDiver VERSION 1.0.3 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Each game has its own release version: what its plugin, its helper and its archive carry.
set(DD_VERSION_SKYRIM 1.0.7)  # released 2026-12-09 (1.0.6 released 2026-12-08)
set(DD_VERSION_FALLOUT4 1.0.0)
set(DD_VERSION_STARFIELD 1.0.0)

# DD_VERSION_* definitions for a version "major.minor.patch", optionally with a test-build suffix ("1.0.4-crashtest"):
# the numbers go into the file versions, the whole text into the reports and the archive name.
function(dd_version_defines out version)
    if(NOT version MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
        message(FATAL_ERROR "version '${version}' is not major.minor.patch")
    endif()
    set(${out} DD_VERSION_MAJOR=${CMAKE_MATCH_1} DD_VERSION_MINOR=${CMAKE_MATCH_2} DD_VERSION_PATCH=${CMAKE_MATCH_3}
        DD_VERSION_STRING="${version}" PARENT_SCOPE)
endfunction()

set(DD_BASE_DEFINES UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
# Tests and test DLLs carry the project version.
dd_version_defines(dd_project_version ${PROJECT_VERSION})
set(DD_DEFINES ${DD_BASE_DEFINES} ${dd_project_version})
set(DD_OPTIONS /W4 /WX /permissive- /utf-8 /EHsc /Zi)

# --- game plugin: one source, built for SKSE and for F4SE ---------------------------------

set(DD_PLUGIN_SOURCES
    src/plugin/CrashCapture.cpp
    src/plugin/Exports.cpp
    src/plugin/LoadingScreen.cpp
    src/plugin/LockWatch.cpp
    src/plugin/Log.cpp
    src/plugin/Menu.cpp
    src/plugin/Plugin.cpp
    src/plugin/TaskTracking.cpp
    src/plugin/version.rc)

function(dd_add_plugin target game_define folder version)
    add_library(${target} SHARED ${DD_PLUGIN_SOURCES})
    target_include_directories(${target} PRIVATE src)
    dd_version_defines(version_defines ${version})
    target_compile_definitions(${target} PRIVATE ${DD_BASE_DEFINES} ${version_defines} ${game_define})
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${DD_OPTIONS}>)
    target_link_libraries(${target} PRIVATE shell32 ole32 wer psapi)
    set(out ${CMAKE_BINARY_DIR}/${folder}/$<CONFIG>)
    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME DumpDiver
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY ${out}
        LIBRARY_OUTPUT_DIRECTORY ${out}
        ARCHIVE_OUTPUT_DIRECTORY ${out}
        PDB_OUTPUT_DIRECTORY ${out})
    # the archive ships a public-symbols PDB, enough for crash loggers and Dump Diver to name functions
    set(public_pdb ${CMAKE_BINARY_DIR}/${folder}/public-pdb/DumpDiver.pdb)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/${folder}/public-pdb)
    target_link_options(${target} PRIVATE /DEBUG /OPT:REF /OPT:ICF "/PDBSTRIPPED:${public_pdb}")
endfunction()

dd_add_plugin(DumpDiverSkyrim DD_GAME_SKYRIM skyrim ${DD_VERSION_SKYRIM})
dd_add_plugin(DumpDiverFallout4 DD_GAME_FALLOUT4 fallout4 ${DD_VERSION_FALLOUT4})
dd_add_plugin(DumpDiverStarfield DD_GAME_STARFIELD starfield ${DD_VERSION_STARFIELD})
target_sources(DumpDiverStarfield PRIVATE src/plugin/StarfieldRuntime.cpp)

# --- helper -------------------------------------------------------------------------------

set(DD_HELPER_CORE
    src/helper/Analyze.cpp
    src/helper/Archives.cpp
    src/helper/GameLabels.cpp
    src/helper/GameNames.cpp
    src/helper/Process.cpp
    src/helper/Records.cpp
    src/helper/Report.cpp
    src/helper/SnapshotFile.cpp
    src/helper/Util.cpp)
set(DD_HELPER_LIBS dbghelp psapi version user32 advapi32 shell32 winmm wevtapi pdh dxgi ole32 bcrypt)

# One helper per game, the same code with that game's version: DumpDiverHelper.exe next to the game's plugin in
# build/<folder>/<config>.
function(dd_add_helper target folder version)
    # An optional picture for the freeze and crash prompts (RCDATA 101 in the helper, see Prompt.cpp LoadPicture).
    set(art ${ARGN})
    set(art_rc)
    if(art)
        set(art_rc ${CMAKE_BINARY_DIR}/${folder}/PromptArt.rc)
        file(CONFIGURE OUTPUT ${art_rc} CONTENT "101 RCDATA \"${CMAKE_SOURCE_DIR}/${art}\"\n" @ONLY)
    endif()
    add_executable(${target} WIN32
        ${DD_HELPER_CORE}
        src/helper/Capture.cpp
        src/helper/References.cpp
        src/helper/Main.cpp
        src/helper/Prompt.cpp
        src/helper/Stack.cpp
        src/helper/version.rc
        ${art_rc}
        src/helper/DumpDiverHelper.manifest)
    if(art)
        set_source_files_properties(${art_rc} PROPERTIES OBJECT_DEPENDS ${CMAKE_SOURCE_DIR}/${art})
    endif()
    target_include_directories(${target} PRIVATE src)
    dd_version_defines(version_defines ${version})
    target_compile_definitions(${target} PRIVATE ${DD_BASE_DEFINES} ${version_defines})
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${DD_OPTIONS}>)
    target_link_libraries(${target} PRIVATE ${DD_HELPER_LIBS} gdiplus)
    target_link_options(${target} PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    set(out ${CMAKE_BINARY_DIR}/${folder}/$<CONFIG>)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME DumpDiverHelper RUNTIME_OUTPUT_DIRECTORY ${out}
                                               PDB_OUTPUT_DIRECTORY ${out})
endfunction()

dd_add_helper(DumpDiverHelperSkyrim skyrim ${DD_VERSION_SKYRIM} src/helper/art/prompt-skyrim.png)
dd_add_helper(DumpDiverHelperFallout4 fallout4 ${DD_VERSION_FALLOUT4})
dd_add_helper(DumpDiverHelperStarfield starfield ${DD_VERSION_STARFIELD} src/helper/art/prompt-starfield.png)

# The WER runtime exception module WerFault.exe loads when the game dies (fast fails), next to each game's helper.
function(dd_add_wer target folder version)
    add_library(${target} SHARED src/wer/WerModule.cpp)
    target_include_directories(${target} PRIVATE src)
    dd_version_defines(version_defines ${version})
    target_compile_definitions(${target} PRIVATE ${DD_BASE_DEFINES} ${version_defines})
    target_compile_options(${target} PRIVATE ${DD_OPTIONS})
    target_link_options(${target} PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    set(out ${CMAKE_BINARY_DIR}/${folder}/$<CONFIG>)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME DumpDiverWer PREFIX "" RUNTIME_OUTPUT_DIRECTORY ${out}
                                               LIBRARY_OUTPUT_DIRECTORY ${out} ARCHIVE_OUTPUT_DIRECTORY ${out}/wer-lib
                                               PDB_OUTPUT_DIRECTORY ${out})
endfunction()

dd_add_wer(DumpDiverWerSkyrim skyrim ${DD_VERSION_SKYRIM})
dd_add_wer(DumpDiverWerFallout4 fallout4 ${DD_VERSION_FALLOUT4})
dd_add_wer(DumpDiverWerStarfield starfield ${DD_VERSION_STARFIELD})

# --- tests (opt-in: nothing here runs during the build) -----------------------------------

# Unit tests of the analysis on hand-made snapshots.
add_executable(dd_analysis_tests test/analysis_tests.cpp ${DD_HELPER_CORE} src/helper/Capture.cpp src/helper/References.cpp
                                 src/helper/Stack.cpp)
target_include_directories(dd_analysis_tests PRIVATE src)
target_compile_definitions(dd_analysis_tests PRIVATE ${DD_DEFINES})
target_compile_options(dd_analysis_tests PRIVATE ${DD_OPTIONS})
target_link_libraries(dd_analysis_tests PRIVATE ${DD_HELPER_LIBS})

# Real captures (.ddsnap) kept as tests: the analysis must still name what each one expects.
add_executable(dd_replay_tests test/replay_tests.cpp ${DD_HELPER_CORE})
target_include_directories(dd_replay_tests PRIVATE src)
target_compile_definitions(dd_replay_tests PRIVATE ${DD_DEFINES})
target_compile_options(dd_replay_tests PRIVATE ${DD_OPTIONS})
target_link_libraries(dd_replay_tests PRIVATE ${DD_HELPER_LIBS})

# The freeze prompt, on a desktop of its own: it closes when the game is back or gone, and no key
# quits the game.
add_executable(dd_prompt_tests test/prompt_tests.cpp src/helper/Prompt.cpp src/helper/Util.cpp)
target_include_directories(dd_prompt_tests PRIVATE src)
target_compile_definitions(dd_prompt_tests PRIVATE ${DD_DEFINES})
target_compile_options(dd_prompt_tests PRIVATE ${DD_OPTIONS})
target_link_libraries(dd_prompt_tests PRIVATE ${DD_HELPER_LIBS} gdiplus)

# A stand-in game (neutral name on purpose) that loads the Skyrim build of the plugin like SKSE
# does and freezes on request, with a DLL that causes each freeze and a decoy that must not be
# blamed.
add_library(DDTestCulprit SHARED test/culprit.cpp)
target_compile_options(DDTestCulprit PRIVATE ${DD_OPTIONS})
# a full PDB, so the helper sees its inline frames the way it does for mods that ship one
target_link_options(DDTestCulprit PRIVATE /DEBUG)
# crashes through the shared C runtime (the C runtime handler scenarios): the DLL runtime on purpose
add_library(DDTestCrtCulprit SHARED test/crtculprit.cpp)
target_compile_options(DDTestCrtCulprit PRIVATE ${DD_OPTIONS})
target_link_options(DDTestCrtCulprit PRIVATE /DEBUG)
set_property(TARGET DDTestCrtCulprit PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
add_library(DDTestDecoy SHARED test/decoy.cpp)
target_compile_options(DDTestDecoy PRIVATE ${DD_OPTIONS})
add_library(DDTestCrashLogger SHARED test/test_crash_logger.cpp)
target_compile_options(DDTestCrashLogger PRIVATE ${DD_OPTIONS})
add_executable(DumpDiverTestHost test/host.cpp)
target_include_directories(DumpDiverTestHost PRIVATE src)
target_compile_definitions(DumpDiverTestHost PRIVATE ${DD_DEFINES})
target_compile_options(DumpDiverTestHost PRIVATE ${DD_OPTIONS})
target_link_libraries(DumpDiverTestHost PRIVATE user32)
# No console window, whatever starts it (Windows Terminal would show one on the user's desktop).
set_target_properties(DumpDiverTestHost PROPERTIES ENABLE_EXPORTS ON WIN32_EXECUTABLE ON)
target_link_options(DumpDiverTestHost PRIVATE /ENTRY:wmainCRTStartup)

add_executable(DumpDiverStarfieldTestHost test/starfield_host.cpp)
target_include_directories(DumpDiverStarfieldTestHost PRIVATE src)
target_compile_definitions(DumpDiverStarfieldTestHost PRIVATE ${DD_DEFINES})
target_compile_options(DumpDiverStarfieldTestHost PRIVATE ${DD_OPTIONS})
target_link_libraries(DumpDiverStarfieldTestHost PRIVATE user32 synchronization)
set_target_properties(DumpDiverStarfieldTestHost PROPERTIES ENABLE_EXPORTS ON WIN32_EXECUTABLE ON)
target_link_options(DumpDiverStarfieldTestHost PRIVATE /ENTRY:wmainCRTStartup)

add_executable(DumpDiverFallout4TestHost test/fo4_host.cpp)
target_include_directories(DumpDiverFallout4TestHost PRIVATE src)
target_compile_definitions(DumpDiverFallout4TestHost PRIVATE ${DD_DEFINES})
target_compile_options(DumpDiverFallout4TestHost PRIVATE ${DD_OPTIONS})
target_link_libraries(DumpDiverFallout4TestHost PRIVATE user32)
set_target_properties(DumpDiverFallout4TestHost PROPERTIES ENABLE_EXPORTS ON WIN32_EXECUTABLE ON)
target_link_options(DumpDiverFallout4TestHost PRIVATE /ENTRY:wmainCRTStartup)

# In-game freeze trigger for the lab runs (never packaged).
function(dd_add_freeze_test target game_define folder)
    add_library(${target} SHARED test/freezetest.cpp test/AddressLibrary.cpp)
    target_include_directories(${target} PRIVATE src)
    target_compile_definitions(${target} PRIVATE ${DD_DEFINES} ${game_define})
    target_compile_options(${target} PRIVATE ${DD_OPTIONS})
    target_link_libraries(${target} PRIVATE shell32 ole32 user32)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME DumpDiverFreezeTest PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/${folder}-test/$<CONFIG>
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/${folder}-test/$<CONFIG>
        PDB_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/${folder}-test/$<CONFIG>)
endfunction()
dd_add_freeze_test(DumpDiverFreezeTestSkyrim DD_GAME_SKYRIM skyrim)
dd_add_freeze_test(DumpDiverFreezeTestFallout4 DD_GAME_FALLOUT4 fallout4)
dd_add_freeze_test(DumpDiverFreezeTestStarfield DD_GAME_STARFIELD starfield)

add_executable(dd_scenario_tests test/scenario_tests.cpp)
target_include_directories(dd_scenario_tests PRIVATE src)
target_compile_definitions(dd_scenario_tests PRIVATE ${DD_DEFINES})
target_compile_options(dd_scenario_tests PRIVATE ${DD_OPTIONS})
add_dependencies(dd_scenario_tests DumpDiverTestHost DDTestCulprit DDTestCrtCulprit DDTestDecoy DumpDiverSkyrim DumpDiverHelperSkyrim
                 DumpDiverWerSkyrim)

add_executable(dd_starfield_scenarios test/starfield_scenarios.cpp)
target_include_directories(dd_starfield_scenarios PRIVATE src)
target_compile_definitions(dd_starfield_scenarios PRIVATE ${DD_DEFINES})
target_compile_options(dd_starfield_scenarios PRIVATE ${DD_OPTIONS})
add_dependencies(dd_starfield_scenarios DumpDiverStarfieldTestHost DDTestCulprit DDTestCrtCulprit DDTestDecoy DDTestCrashLogger
                 DumpDiverStarfield DumpDiverHelperStarfield DumpDiverWerStarfield)

add_executable(dd_fo4_scenarios test/fo4_scenarios.cpp)
target_include_directories(dd_fo4_scenarios PRIVATE src)
target_compile_definitions(dd_fo4_scenarios PRIVATE ${DD_DEFINES})
target_compile_options(dd_fo4_scenarios PRIVATE ${DD_OPTIONS})
add_dependencies(dd_fo4_scenarios DumpDiverFallout4TestHost DDTestCulprit DDTestCrtCulprit DDTestDecoy DDTestCrashLogger
                 DumpDiverFallout4 DumpDiverHelperFallout4 DumpDiverWerFallout4)

enable_testing()
add_test(NAME analysis COMMAND dd_analysis_tests)
add_test(NAME replay COMMAND dd_replay_tests ${CMAKE_SOURCE_DIR}/test/corpus)
add_test(NAME prompt COMMAND dd_prompt_tests)
add_test(NAME scenarios
    COMMAND dd_scenario_tests $<TARGET_FILE:DumpDiverTestHost> $<TARGET_FILE:DumpDiverSkyrim>
            $<TARGET_FILE:DumpDiverHelperSkyrim> $<TARGET_FILE:DDTestCulprit> $<TARGET_FILE:DDTestDecoy>)
add_test(NAME starfield_scenarios
    COMMAND dd_starfield_scenarios $<TARGET_FILE:DumpDiverStarfieldTestHost> $<TARGET_FILE:DumpDiverStarfield>
            $<TARGET_FILE:DumpDiverHelperStarfield> $<TARGET_FILE:DDTestCulprit> $<TARGET_FILE:DDTestDecoy>)
add_test(NAME fo4_scenarios
    COMMAND dd_fo4_scenarios $<TARGET_FILE:DumpDiverFallout4TestHost> $<TARGET_FILE:DumpDiverFallout4>
            $<TARGET_FILE:DumpDiverHelperFallout4> $<TARGET_FILE:DDTestCulprit> $<TARGET_FILE:DDTestDecoy>)

# --- release archives ---------------------------------------------------------------------

# Fallout 4 gets the same INI without the SKSE Menu Framework line.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/dist/DumpDiver.ini)
file(READ ${CMAKE_SOURCE_DIR}/dist/DumpDiver.ini dd_ini)
string(REGEX REPLACE "; With SKSE Menu Framework[^\n]*\n" "" dd_ini_f4 "${dd_ini}")
string(REPLACE "<game>\\SKSE\\DumpDiver (or F4SE\\DumpDiver)" "Fallout4\\F4SE\\DumpDiver" dd_ini_f4 "${dd_ini_f4}")
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/fallout4)
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/fallout4/DumpDiver.ini CONTENT "${dd_ini_f4}" @ONLY)

# Starfield gets the same INI without the SKSE Menu Framework line, pointing to Starfield\SFSE\DumpDiver.
string(REGEX REPLACE "; With SKSE Menu Framework[^\n]*\n" "" dd_ini_sf "${dd_ini}")
string(REPLACE "<game>\\SKSE\\DumpDiver (or F4SE\\DumpDiver)" "Starfield\\SFSE\\DumpDiver" dd_ini_sf "${dd_ini_sf}")
string(REPLACE "a crash logger such as Crash Logger still writes its log" "a crash logger such as Trainwreck or Starfield Engine Fixes still writes its log" dd_ini_sf "${dd_ini_sf}")
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/starfield)
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/starfield/DumpDiver.ini CONTENT "${dd_ini_sf}" @ONLY)

function(dd_add_package name plugin helper wer loader folder ini version)
    set(extra ${ARGN})  # a folder whose contents go to the archive root
    set(extra_roots)
    if(extra)
        file(GLOB extra_roots RELATIVE ${extra} ${extra}/*)
    endif()
    set(stage ${CMAKE_BINARY_DIR}/package-${folder})
    set(archive ${CMAKE_BINARY_DIR}/${name}-${version}.zip)
    # the game's function names per build, for the reports (tools/game-names makes them from the Ghidra project)
    file(GLOB game_names ${CMAKE_SOURCE_DIR}/dist/GameNames/${folder}/*.ddnames)
    set(names_commands)
    if(game_names)
        set(names_commands
            COMMAND ${CMAKE_COMMAND} -E make_directory ${stage}/${loader}/Plugins/DumpDiver/GameNames
            COMMAND ${CMAKE_COMMAND} -E copy ${game_names} ${stage}/${loader}/Plugins/DumpDiver/GameNames)
    endif()
    add_custom_target(package_${folder}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${stage} ${archive}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${stage}/${loader}/Plugins/DumpDiver
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${plugin}> ${CMAKE_BINARY_DIR}/${folder}/public-pdb/DumpDiver.pdb
                ${ini} ${stage}/${loader}/Plugins
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${helper}> $<TARGET_FILE:${wer}> ${stage}/${loader}/Plugins/DumpDiver
        ${names_commands}
        # extra folders at the archive root (Fallout 4: the MCM page)
        COMMAND ${CMAKE_COMMAND} -E $<IF:$<BOOL:${extra}>,copy_directory,true> ${extra} ${stage}
        COMMAND ${CMAKE_COMMAND} -E chdir ${stage} ${CMAKE_COMMAND} -E tar cf ${archive} --format=zip ${loader} ${extra_roots}
        DEPENDS ${plugin} ${helper} ${wer}
        COMMENT "Packaging ${archive}")
endfunction()

dd_add_package(DumpDiver-Skyrim DumpDiverSkyrim DumpDiverHelperSkyrim DumpDiverWerSkyrim SKSE skyrim ${CMAKE_SOURCE_DIR}/dist/DumpDiver.ini
    ${DD_VERSION_SKYRIM})
dd_add_package(DumpDiver-Fallout4 DumpDiverFallout4 DumpDiverHelperFallout4 DumpDiverWerFallout4 F4SE fallout4
    ${CMAKE_BINARY_DIR}/fallout4/DumpDiver.ini ${DD_VERSION_FALLOUT4} ${CMAKE_SOURCE_DIR}/dist/fallout4)
dd_add_package(DumpDiverSF DumpDiverStarfield DumpDiverHelperStarfield DumpDiverWerStarfield SFSE starfield
    ${CMAKE_BINARY_DIR}/starfield/DumpDiver.ini ${DD_VERSION_STARFIELD})
