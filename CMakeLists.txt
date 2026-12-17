cmake_minimum_required(VERSION 3.22)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

option(CERES_BUILD_UNIVERSAL "Build arm64 and x86_64 slices on macOS" ON)

# These must be established before project() so CMake's compiler checks use the
# same deployment target and architectures as the final plug-in.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING
            "Minimum supported macOS version")
    endif()

    if(CERES_BUILD_UNIVERSAL AND NOT DEFINED CMAKE_OSX_ARCHITECTURES)
        set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING
            "macOS architectures")
    endif()
endif()

# C is required in addition to C++: JUCE's macOS plug-in wrappers (AU and
# Standalone) compile C/Objective-C sources with non-Xcode generators too.
project(Ceres VERSION 1.1.14 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(CERES_BUILD_PLUGIN "Build the JUCE plug-in and standalone app" ON)
option(CERES_BUILD_CLAP "Build the CLAP format through clap-juce-extensions" ON)
option(CERES_BUILD_TOOLS "Build native audio tools" ON)
set(CERES_JUCE_PATH "" CACHE PATH
    "Optional path to a local JUCE 8.0.14 checkout (avoids downloading JUCE)")
set(CERES_CLAP_JUCE_EXTENSIONS_PATH "" CACHE PATH
    "Optional path to a local clap-juce-extensions checkout with submodules")

include(CTest)

option(CERES_SANITIZE "Compatibility alias for CERES_ENABLE_SANITIZERS" OFF)
option(CERES_ENABLE_SANITIZERS "Instrument development builds with ASan and UBSan" OFF)
option(CERES_BUILD_FUZZER "Build CeresDspFuzz as a Clang libFuzzer target" OFF)
option(CERES_REQUIRE_PYTHON_TESTS "Fail to configure without the interpreter the Python checks need" OFF)
if(CERES_SANITIZE)
    set(CERES_ENABLE_SANITIZERS ON)
endif()
if(CERES_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "CERES_ENABLE_SANITIZERS requires Clang or GCC")
    endif()
    add_compile_options(-fsanitize=address,undefined,float-cast-overflow
                        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined,float-cast-overflow)
endif()

if(NOT MSVC)
    # The Rack toolchain never joins a multiply and an add into one rounding,
    # and neither does this build, so a render is the same bits wherever it
    # is built.
    add_compile_options(-ffp-contract=off)
endif()

# The circuit engine: `ceres_native` (native ABI, with the research presets) and
# `ceres_embedded` (the Rack adapter's ABI). The JUCE plug-in links the native
# library as CeresDSP.
set(CERES_IDENTITY_FILES Source/DSP/ceres.hpp Source/DSP/ceres.cpp Tools/render_main.cpp Tools/build_identity.hpp.in CMakeLists.txt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CERES_IDENTITY_FILES})
set(CERES_SOURCE_JSON "{")
set(CERES_IDENTITY_SEPARATOR "")
foreach(CERES_IDENTITY_FILE IN LISTS CERES_IDENTITY_FILES)
  file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${CERES_IDENTITY_FILE}" CERES_IDENTITY_HASH)
  string(APPEND CERES_SOURCE_JSON "${CERES_IDENTITY_SEPARATOR}\"${CERES_IDENTITY_FILE}\":\"${CERES_IDENTITY_HASH}\"")
  set(CERES_IDENTITY_SEPARATOR ",")
endforeach()
string(APPEND CERES_SOURCE_JSON "}")
configure_file(Tools/build_identity.hpp.in generated/build_identity.hpp @ONLY)

# Not `ceres`: Windows file names ignore case, so the Visual Studio generator
# would write it and the plug-in's `Ceres` to one project file, which then
# references itself. The file keeps the name the evidence scripts link.
add_subdirectory(External/ProtocodusDSP)

add_library(ceres_native STATIC Source/DSP/ceres.cpp)
set_target_properties(ceres_native PROPERTIES OUTPUT_NAME ceres)
add_library(ceres_embedded STATIC Source/DSP/ceres.cpp)
target_compile_definitions(ceres_embedded PUBLIC CERES_EMBEDDED_TARGET=1)
foreach(target ceres_native ceres_embedded)
  target_include_directories(${target} PUBLIC Source/DSP)
  target_link_libraries(${target} PUBLIC Protocodus::DSP)
  set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endforeach()
if(NOT MSVC)
  target_compile_options(ceres_embedded PRIVATE -fno-exceptions)
endif()

add_library(CeresDSP ALIAS ceres_native)
# The Rack Extension toolchain is C++17 and compiles Source/DSP/ceres.cpp with
# CERES_EMBEDDED_TARGET. Compiling the shipping engine that way here, with the
# warnings on, builtins/exceptions/RTTI off, and Rack alignment/global checks
# active, keeps it portable for the Rack adapter.
if(NOT MSVC)
  add_library(CeresDSPCxx17 OBJECT Source/DSP/ceres.cpp)
  target_include_directories(CeresDSPCxx17 PRIVATE Source/DSP)
  target_link_libraries(CeresDSPCxx17 PRIVATE Protocodus::DSP)
  target_compile_definitions(CeresDSPCxx17 PRIVATE CERES_EMBEDDED_TARGET=1)
  set_target_properties(CeresDSPCxx17 PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
  target_compile_options(CeresDSPCxx17 PRIVATE
    -Wall -Wextra -Wpedantic -Werror -fno-exceptions -fno-rtti -fno-builtin)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(CeresDSPCxx17 PRIVATE
      -fnew-alignment=8 -fno-aligned-allocation -Wover-aligned
      -Wglobal-constructors -Wexit-time-destructors)
  endif()
  if(CERES_ENABLE_SANITIZERS)
    target_compile_options(CeresDSPCxx17 PRIVATE -fno-sanitize=all)
  endif()
endif()
if(CERES_BUILD_TOOLS)
add_executable(ceres_render Tools/render_main.cpp)
set_target_properties(ceres_render PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_include_directories(ceres_render PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(ceres_render PRIVATE ceres_native)
endif()


if(CERES_BUILD_PLUGIN)
    if(CERES_JUCE_PATH)
        if(NOT EXISTS "${CERES_JUCE_PATH}/CMakeLists.txt")
            message(FATAL_ERROR
                "CERES_JUCE_PATH does not contain a JUCE CMakeLists.txt: ${CERES_JUCE_PATH}")
        endif()
        add_subdirectory("${CERES_JUCE_PATH}"
                         "${CMAKE_CURRENT_BINARY_DIR}/JUCE" EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(
            JUCE
            # JUCE 8.0.14, pinned to its immutable release commit and archive
            # checksum so automated release builds cannot follow a moved tag.
            URL https://github.com/juce-framework/JUCE/archive/2cdfca8feb300fb424002ba2c2751569e5bacb64.tar.gz
            URL_HASH SHA256=814019716960a16f8f850a1593eeb56e2f21910aff2d673f7d3513b4ebaf251d)
        FetchContent_MakeAvailable(JUCE)
    endif()

    if(CERES_BUILD_CLAP)
        if(CERES_CLAP_JUCE_EXTENSIONS_PATH)
            foreach(required_file IN ITEMS CMakeLists.txt
                    clap-libs/clap/CMakeLists.txt
                    clap-libs/clap-helpers/CMakeLists.txt)
                if(NOT EXISTS "${CERES_CLAP_JUCE_EXTENSIONS_PATH}/${required_file}")
                    message(FATAL_ERROR
                        "CERES_CLAP_JUCE_EXTENSIONS_PATH is missing ${required_file}; "
                        "use a checkout with git submodule update --init --recursive")
                endif()
            endforeach()
            add_subdirectory("${CERES_CLAP_JUCE_EXTENSIONS_PATH}"
                             "${CMAKE_CURRENT_BINARY_DIR}/clap-juce-extensions"
                             EXCLUDE_FROM_ALL)
        else()
            include(FetchContent)
            FetchContent_Declare(
                clap_juce_extensions
                GIT_REPOSITORY https://github.com/free-audio/clap-juce-extensions.git
                GIT_TAG c1a5ad025f95d01e03267857fa8276ebeed16500
                # Archive downloads omit these gitlinks. Fetch both dependencies
                # at the immutable revisions recorded by the wrapper commit.
                GIT_SUBMODULES clap-libs/clap clap-libs/clap-helpers
                GIT_SUBMODULES_RECURSE TRUE)
            FetchContent_MakeAvailable(clap_juce_extensions)
        endif()
    endif()

    if(APPLE)
        set(CERES_PLUGIN_FORMATS VST3 AU Standalone)
    else()
        set(CERES_PLUGIN_FORMATS VST3 Standalone)
    endif()

    juce_add_plugin(Ceres
        VERSION ${PROJECT_VERSION}
        COMPANY_NAME "Protocodus"
        COMPANY_WEBSITE "https://protocodus.cz"
        COMPANY_EMAIL "protocodus@proton.me"
        COMPANY_COPYRIGHT "Copyright (c) 2026 Protocodus"
        BUNDLE_ID "cz.protocodus.ceres"
        PLUGIN_MANUFACTURER_CODE Cers
        PLUGIN_CODE Cer1
        PRODUCT_NAME "Ceres"
        DESCRIPTION "Ceres virtual instrument"
        FORMATS ${CERES_PLUGIN_FORMATS}
        VST3_CATEGORIES Instrument Synth
        AU_MAIN_TYPE kAudioUnitType_MusicDevice
        IS_SYNTH TRUE
        NEEDS_MIDI_INPUT TRUE
        NEEDS_MIDI_OUTPUT FALSE
        IS_MIDI_EFFECT FALSE
        EDITOR_WANTS_KEYBOARD_FOCUS FALSE
        AU_SANDBOX_SAFE TRUE
        COPY_PLUGIN_AFTER_BUILD FALSE)

    if(CERES_BUILD_CLAP)
        # CLAP is supplied by the JUCE extension, outside JUCE's FORMATS list.
        clap_juce_extensions_plugin(TARGET Ceres
            CLAP_ID "cz.protocodus.ceres"
            CLAP_FEATURES instrument synthesizer stereo)
    endif()

    juce_generate_juce_header(Ceres)

    target_sources(Ceres PRIVATE
        Source/PluginControls.h
        Source/PluginProcessor.cpp
        Source/PluginProcessor.h
        Source/PluginEditor.cpp
        Source/PluginEditor.h)

    target_link_libraries(Ceres
        PRIVATE
            CeresDSP
            juce::juce_audio_utils
        PUBLIC
            juce::juce_recommended_config_flags
            juce::juce_recommended_lto_flags
            juce::juce_recommended_warning_flags)

    # The About box names the package this binary ships in, with the build
    # number read the way scripts/release_metadata.py reads it.
    if(NOT "$ENV{BUILD_NUMBER}" STREQUAL "")
        set(CERES_BUILD_NUMBER "$ENV{BUILD_NUMBER}")
    elseif(NOT "$ENV{GITHUB_RUN_NUMBER}" STREQUAL "")
        set(CERES_BUILD_NUMBER "$ENV{GITHUB_RUN_NUMBER}")
    else()
        set(CERES_BUILD_NUMBER "local")
    endif()

    target_compile_definitions(Ceres
        PUBLIC
            JUCE_WEB_BROWSER=0
            JUCE_USE_CURL=0
            JUCE_VST3_CAN_REPLACE_VST2=0
        PRIVATE
            CERES_BUILD_IDENTITY="${PROJECT_VERSION}-build.${CERES_BUILD_NUMBER}")
    if(CERES_BUILD_CLAP)
        # The processor marks EXT IN as a non-main CLAP port.
        target_compile_definitions(Ceres PUBLIC CERES_CLAP_EXTENSIONS=1)
    endif()
endif()

if(CERES_BUILD_TOOLS)
    # The README demos: the circuit research presets, the plug-in's programs,
    # played through ceres::Synth. PresetDemoRenderer.h is the unchanged
    # portfolio copy.
    add_executable(RenderCeresPresetDemos Tools/RenderPresetDemos.cpp)
    find_package(Threads REQUIRED)
    target_link_libraries(RenderCeresPresetDemos PRIVATE ceres_native Threads::Threads)
    # PluginControls.h names the programs the demos carry.
    target_include_directories(RenderCeresPresetDemos PRIVATE Source)
    set_target_properties(RenderCeresPresetDemos PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        target_compile_options(RenderCeresPresetDemos PRIVATE /W4 /permissive-)
    else()
        target_compile_options(RenderCeresPresetDemos PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(BUILD_TESTING)
  add_executable(ceres_configuration_tests Tests/ConfigurationTests.cpp)
  target_link_libraries(ceres_configuration_tests PRIVATE ceres_native)
  add_test(NAME Ceres.configuration_contracts COMMAND ceres_configuration_tests)
  add_executable(ceres_noise_quality_tests Tests/NoiseQualityTests.cpp)
  target_link_libraries(ceres_noise_quality_tests PRIVATE ceres_native)
  add_test(NAME Ceres.noise_quality_contracts COMMAND ceres_noise_quality_tests)
  add_executable(ceres_oscillator_circuit_tests Tests/OscillatorCircuitTests.cpp)
  target_link_libraries(ceres_oscillator_circuit_tests PRIVATE ceres_native)
  add_test(NAME Ceres.oscillator_circuit_contracts COMMAND ceres_oscillator_circuit_tests)
  add_executable(ceres_tests Tests/dsp_tests.cpp)
  target_link_libraries(ceres_tests PRIVATE ceres_native)
  add_test(NAME Ceres.native_dsp_contracts COMMAND ceres_tests)
  add_executable(ceres_sound_path_tests Tests/SoundPathTests.cpp)
  target_link_libraries(ceres_sound_path_tests PRIVATE ceres_native)
  add_test(NAME Ceres.sound_path_circuit_contracts COMMAND ceres_sound_path_tests)
  add_executable(ceres_panel_lever_tests Tests/PanelLeverTests.cpp)
  target_link_libraries(ceres_panel_lever_tests PRIVATE ceres_native)
  add_test(NAME Ceres.panel_lever_contracts COMMAND ceres_panel_lever_tests)
  add_executable(ceres_capacitor_tests Tests/CapacitorContinuityTests.cpp)
  target_link_libraries(ceres_capacitor_tests PRIVATE ceres_native)
  add_test(NAME Ceres.capacitor_continuity_contracts COMMAND ceres_capacitor_tests)
  add_executable(ceres_ring_depth_tests Tests/RingDepthContinuityTests.cpp)
  target_link_libraries(ceres_ring_depth_tests PRIVATE ceres_native)
  add_test(NAME Ceres.ring_depth_continuity_contracts COMMAND ceres_ring_depth_tests)
  add_executable(ceres_ring_carrier_tests Tests/RingCarrierTests.cpp)
  target_link_libraries(ceres_ring_carrier_tests PRIVATE ceres_native)
  add_test(NAME Ceres.ring_carrier_circuit_contracts COMMAND ceres_ring_carrier_tests)
  add_executable(ceres_ring_switching_tests Tests/RingSwitchingTests.cpp)
  target_link_libraries(ceres_ring_switching_tests PRIVATE ceres_native)
  add_test(NAME Ceres.ring_switching_circuit_contracts COMMAND ceres_ring_switching_tests)
  add_executable(ceres_expression_tests Tests/ExpressionTests.cpp)
  target_link_libraries(ceres_expression_tests PRIVATE ceres_native)
  add_test(NAME Ceres.voice_expression_contracts COMMAND ceres_expression_tests)
  add_executable(ceres_note_reuse_tests Tests/NoteReuseTests.cpp)
  target_link_libraries(ceres_note_reuse_tests PRIVATE ceres_native)
  add_test(NAME Ceres.note_reuse_contracts COMMAND ceres_note_reuse_tests)
  add_executable(ceres_fast_note_envelope_tests Tests/FastNoteEnvelopeTests.cpp)
  target_link_libraries(ceres_fast_note_envelope_tests PRIVATE ceres_native)
  add_test(NAME Ceres.fast_note_envelope_contracts COMMAND ceres_fast_note_envelope_tests)
  add_executable(ceres_hardware_realism_tests Tests/HardwareRealismTests.cpp)
  target_link_libraries(ceres_hardware_realism_tests PRIVATE ceres_native)
  add_test(NAME Ceres.hardware_realism_contracts COMMAND ceres_hardware_realism_tests)
  add_executable(ceres_sub_oscillator_tests Tests/SubOscillatorTests.cpp)
  target_link_libraries(ceres_sub_oscillator_tests PRIVATE ceres_native)
  add_test(NAME Ceres.sub_oscillator_contracts COMMAND ceres_sub_oscillator_tests)
  add_executable(ceres_output_stage_tests Tests/OutputStageTests.cpp)
  target_link_libraries(ceres_output_stage_tests PRIVATE ceres_native)
  add_test(NAME Ceres.output_stage_contracts COMMAND ceres_output_stage_tests)
  add_executable(ceres_vcf_key_voltage_tests Tests/VcfKeyVoltageTests.cpp)
  target_link_libraries(ceres_vcf_key_voltage_tests PRIVATE ceres_native)
  add_test(NAME Ceres.vcf_key_voltage_contracts COMMAND ceres_vcf_key_voltage_tests)
  add_executable(ceres_filter_rate_tests Tests/FilterRateTests.cpp)
  target_link_libraries(ceres_filter_rate_tests PRIVATE ceres_native)
  add_test(NAME Ceres.filter_rate_contracts COMMAND ceres_filter_rate_tests)
  add_executable(ceres_level_motion_tests Tests/LevelMotionTests.cpp)
  target_link_libraries(ceres_level_motion_tests PRIVATE ceres_native)
  add_test(NAME Ceres.level_motion_contracts COMMAND ceres_level_motion_tests)
  add_executable(ceres_envelope_circuit_tests Tests/EnvelopeCircuitTests.cpp)
  target_link_libraries(ceres_envelope_circuit_tests PRIVATE ceres_native)
  set_target_properties(ceres_envelope_circuit_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  add_test(NAME Ceres.envelope_circuit_contracts COMMAND ceres_envelope_circuit_tests)
  add_executable(ceres_board_tolerance_tests Tests/BoardToleranceTests.cpp)
  target_link_libraries(ceres_board_tolerance_tests PRIVATE ceres_native)
  add_test(NAME Ceres.board_tolerance_contracts COMMAND ceres_board_tolerance_tests)
  add_executable(ceres_embedded_contract Tests/EmbeddedContract.cpp)
  target_link_libraries(ceres_embedded_contract PRIVATE ceres_embedded)
  if(NOT MSVC)
    target_compile_options(ceres_embedded_contract PRIVATE -fno-exceptions)
  endif()
  add_test(NAME Ceres.embedded_allocation_contract COMMAND ceres_embedded_contract)
  # Front ends build their parameter lists from these descriptors: check them
  # against setParameter in both ABIs, the embedded one without exceptions.
  add_executable(ceres_parameter_descriptor_tests Tests/ParameterDescriptorTests.cpp)
  target_link_libraries(ceres_parameter_descriptor_tests PRIVATE ceres_native)
  add_test(NAME Ceres.parameter_descriptor_contracts COMMAND ceres_parameter_descriptor_tests)
  add_executable(ceres_embedded_parameter_descriptor_tests Tests/ParameterDescriptorTests.cpp)
  target_link_libraries(ceres_embedded_parameter_descriptor_tests PRIVATE ceres_embedded)
  if(NOT MSVC)
    target_compile_options(ceres_embedded_parameter_descriptor_tests PRIVATE -fno-exceptions)
  endif()
  add_test(NAME Ceres.embedded_parameter_descriptor_contracts COMMAND ceres_embedded_parameter_descriptor_tests)
  set_target_properties(ceres_parameter_descriptor_tests ceres_embedded_parameter_descriptor_tests
    PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  add_executable(ceres_native_parity Tests/ParityDriver.cpp)
  target_link_libraries(ceres_native_parity PRIVATE ceres_native)
  # Build the same driver against a previous engine for the byte-exact CPU
  # regression check in Tests/check_cpu_parity.py; no frozen audio fixtures.
  add_executable(ceres_cpu_parity Tests/CpuParityDriver.cpp)
  target_link_libraries(ceres_cpu_parity PRIVATE ceres_native)
  add_executable(ceres_embedded_parity Tests/ParityDriver.cpp)
  target_link_libraries(ceres_embedded_parity PRIVATE ceres_embedded)
  add_executable(ceres_native_configuration_parity Tests/ConfigurationParityDriver.cpp)
  target_link_libraries(ceres_native_configuration_parity PRIVATE ceres_native)
  add_executable(ceres_embedded_configuration_parity Tests/ConfigurationParityDriver.cpp)
  target_link_libraries(ceres_embedded_configuration_parity PRIVATE ceres_embedded)
  add_executable(ceres_native_external_parity Tests/ExternalParityDriver.cpp)
  target_link_libraries(ceres_native_external_parity PRIVATE ceres_native)
  add_executable(ceres_embedded_external_parity Tests/ExternalParityDriver.cpp)
  target_link_libraries(ceres_embedded_external_parity PRIVATE ceres_embedded)
  # The Python checks use the standard library only. CI requires the
  # interpreter, so a missing one cannot silently register fewer tests.
  if(CERES_REQUIRE_PYTHON_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
  else()
    find_package(Python3 COMPONENTS Interpreter)
  endif()
  if(Python3_Interpreter_FOUND)
    add_test(NAME Ceres.benchmark_cpu_provenance COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/test_benchmark_cpu_provenance.py")
    # The committed demo phrases are what the writer writes (G3a).
    add_test(NAME Ceres.DemoMidiSources COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/Tools/write_preset_midi.py" --check)
    if(CERES_BUILD_TOOLS)
      add_test(NAME Ceres.configuration_cli_contract COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_configuration_cli.py"
        --renderer "$<TARGET_FILE:ceres_render>")
    endif()
    add_test(NAME Ceres.configuration_native_embedded_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_configuration_parity.py"
      --native "$<TARGET_FILE:ceres_native_configuration_parity>"
      --embedded "$<TARGET_FILE:ceres_embedded_configuration_parity>")
    add_test(NAME Ceres.native_embedded_audio_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tools/check_embedded.py" --build-dir "$<TARGET_FILE_DIR:ceres_native_parity>"
      --native "$<TARGET_FILE:ceres_native_parity>" --embedded "$<TARGET_FILE:ceres_embedded_parity>")
    add_test(NAME Ceres.active_sound_path_audio_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_sound_path_parity.py" "$<TARGET_FILE_DIR:ceres_native_parity>"
      --native "$<TARGET_FILE:ceres_native_parity>" --embedded "$<TARGET_FILE:ceres_embedded_parity>")
    add_test(NAME Ceres.expression_audio_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_expression_parity.py" "$<TARGET_FILE_DIR:ceres_native_parity>"
      --native "$<TARGET_FILE:ceres_native_parity>" --embedded "$<TARGET_FILE:ceres_embedded_parity>")
    add_test(NAME Ceres.board_tolerance_audio_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_board_tolerance_parity.py" "$<TARGET_FILE_DIR:ceres_native_parity>"
      --native "$<TARGET_FILE:ceres_native_parity>" --embedded "$<TARGET_FILE:ceres_embedded_parity>")
    add_test(NAME Ceres.capacitor_native_embedded_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_capacitor_parity.py" "$<TARGET_FILE_DIR:ceres_native_parity>"
      --native "$<TARGET_FILE:ceres_native_parity>" --embedded "$<TARGET_FILE:ceres_embedded_parity>")
    add_test(NAME Ceres.external_input_audio_parity COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/Tests/check_external_parity.py" "$<TARGET_FILE_DIR:ceres_native_external_parity>"
      --native "$<TARGET_FILE:ceres_native_external_parity>" --embedded "$<TARGET_FILE:ceres_embedded_external_parity>")
  endif()

  # The Rack's SDK refuses a global whose value is worked out when the module
  # loads. GCC folds library calls on constants and hides them, so Clang
  # checks -Wglobal-constructors -Wexit-time-destructors on CeresDSPCxx17 and
  # audits the emitted object for zero load-time initializer sections.
  if(NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND Python3_Interpreter_FOUND)
    add_test(NAME Ceres.NoLoadTimeGlobals
      COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/External/ProtocodusDSP/Tools/check_freestanding_symbols.py"
        --load-time-only --objects $<TARGET_OBJECTS:CeresDSPCxx17>
      COMMAND_EXPAND_LISTS)
    set_tests_properties(Ceres.NoLoadTimeGlobals PROPERTIES LABELS unit)
  else()
    if(CMAKE_GENERATOR_INSTANCE)
      set(CERES_CLANG_HINTS
        "${CMAKE_GENERATOR_INSTANCE}/VC/Tools/Llvm/x64/bin"
        "${CMAKE_GENERATOR_INSTANCE}/VC/Tools/Llvm/bin")
    endif()
    find_program(CERES_CLANGXX NAMES clang++ HINTS ${CERES_CLANG_HINTS})
    if(CERES_CLANGXX)
      set(CERES_STL_MISMATCH "")
      if(WIN32)
        set(CERES_STL_MISMATCH -D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH)
      endif()
      add_test(NAME Ceres.NoLoadTimeGlobals
        COMMAND ${CERES_CLANGXX} -std=c++17 -fsyntax-only -fno-builtin -fno-exceptions
                -DCERES_EMBEDDED_TARGET=1
                -Wall -Wextra -Wpedantic -Werror -Wglobal-constructors -Wexit-time-destructors
                ${CERES_STL_MISMATCH}
                -I${CMAKE_CURRENT_SOURCE_DIR}/Source/DSP
                -I${CMAKE_CURRENT_SOURCE_DIR}/External/ProtocodusDSP/Source
                ${CMAKE_CURRENT_SOURCE_DIR}/Source/DSP/ceres.cpp)
      set_tests_properties(Ceres.NoLoadTimeGlobals PROPERTIES LABELS unit)
    endif()
  endif()

  foreach(target IN ITEMS ceres_configuration_tests ceres_noise_quality_tests ceres_oscillator_circuit_tests ceres_tests ceres_sound_path_tests
      ceres_capacitor_tests ceres_ring_depth_tests ceres_ring_carrier_tests ceres_ring_switching_tests ceres_expression_tests ceres_note_reuse_tests ceres_fast_note_envelope_tests
      ceres_embedded_contract ceres_native_parity ceres_embedded_parity ceres_cpu_parity
      ceres_native_configuration_parity ceres_embedded_configuration_parity
      ceres_native_external_parity ceres_embedded_external_parity)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  endforeach()
    # U4/U8 input fuzzing, one harness built twice. CeresDspFuzzReplay (any
    # compiler, FuzzHarness.h's main) replays the fixed crashes committed in
    # Tests/Fixtures/fuzz/ and then seeded inputs, as a unit test.
    # CeresDspFuzz (CERES_BUILD_FUZZER, Clang) is the libFuzzer target over
    # coverage-instrumented DSP; its short run is the fuzz tier.
    add_executable(CeresDspFuzzReplay Tests/DspFuzz.cpp)
    target_include_directories(CeresDspFuzzReplay PRIVATE Source Source/DSP)
    set_target_properties(CeresDspFuzzReplay PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_link_libraries(CeresDspFuzzReplay PRIVATE CeresDSP)
    target_compile_definitions(CeresDspFuzzReplay PRIVATE PROTOCODUS_FUZZ_MAIN)
    file(GLOB CERES_FUZZ_REPRODUCERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Fixtures/fuzz/*")
    add_test(NAME Ceres.DspFuzzReplay
             COMMAND CeresDspFuzzReplay -seed=1 -runs=300 ${CERES_FUZZ_REPRODUCERS})
    set_tests_properties(Ceres.DspFuzzReplay PROPERTIES TIMEOUT 600 LABELS unit)
    if(CERES_BUILD_FUZZER)
        if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            message(FATAL_ERROR "CERES_BUILD_FUZZER requires Clang")
        endif()
        add_executable(CeresDspFuzz Tests/DspFuzz.cpp Source/DSP/ceres.cpp)
        target_include_directories(CeresDspFuzz PRIVATE Source Source/DSP)
        target_link_libraries(CeresDspFuzz PRIVATE Protocodus::DSP)
        set_target_properties(CeresDspFuzz PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        target_compile_options(CeresDspFuzz PRIVATE
            -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        target_link_options(CeresDspFuzz PRIVATE -fsanitize=fuzzer,address,undefined)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus")
        add_test(NAME Ceres.DspFuzz
                 COMMAND CeresDspFuzz -seed=1 -max_total_time=120 -max_len=4096 -timeout=30 -rss_limit_mb=2048
                         "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus")
        set_tests_properties(Ceres.DspFuzz PROPERTIES TIMEOUT 600 LABELS fuzz)
    endif()

    if(CERES_BUILD_TOOLS)
        # Every preset demo renders finite, audible, under the ceiling, 8-12 s
        # long and bit-identical on a second render.
        add_test(NAME Ceres.AudioDemos
                 COMMAND RenderCeresPresetDemos --jobs 4 --check
                         "${CMAKE_CURRENT_SOURCE_DIR}/Docs/audio/midi")
        set_tests_properties(Ceres.AudioDemos PROPERTIES TIMEOUT 900 LABELS audio)
        # U7: the same demos timed on one thread against the budget in
        # Tools/RenderPresetDemos.cpp. Timing means nothing instrumented.
        if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT CERES_ENABLE_SANITIZERS)
            add_test(NAME Ceres.CpuBudget
                     COMMAND RenderCeresPresetDemos --cpu --json "${CMAKE_BINARY_DIR}/cpu.json"
                             "${CMAKE_CURRENT_SOURCE_DIR}/Docs/audio/midi")
            set_tests_properties(Ceres.CpuBudget PROPERTIES TIMEOUT 900 LABELS perf RUN_SERIAL TRUE)
        endif()
    endif()

    if(CERES_BUILD_PLUGIN)
        foreach(suite IN ITEMS PluginProcessor ParameterMatrix)
            add_executable(Ceres${suite}Tests Tests/${suite}Tests.cpp)
            target_link_libraries(Ceres${suite}Tests PRIVATE Ceres)
            target_include_directories(Ceres${suite}Tests PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/Source"
                "$<TARGET_PROPERTY:Ceres,JUCE_GENERATED_SOURCES_DIRECTORY>"
                "$<TARGET_PROPERTY:Ceres,INCLUDE_DIRECTORIES>")
        endforeach()

        # The render tier compares the screenshot's size with the committed
        # one only while the editor source is the one that rendered it: the
        # PNG carries this hash of it, line endings normalised.
        set(CERES_EDITOR_SOURCES Source/PluginEditor.h Source/PluginEditor.cpp)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CERES_EDITOR_SOURCES})
        set(CERES_EDITOR_SOURCE_TEXT "")
        foreach(editor_source IN LISTS CERES_EDITOR_SOURCES)
            file(READ "${CMAKE_CURRENT_SOURCE_DIR}/${editor_source}" editor_text)
            string(REPLACE "\r\n" "\n" editor_text "${editor_text}")
            string(APPEND CERES_EDITOR_SOURCE_TEXT "${editor_source}\n${editor_text}")
        endforeach()
        string(SHA256 CERES_EDITOR_SOURCE_ID "${CERES_EDITOR_SOURCE_TEXT}")
        target_compile_definitions(CeresPluginProcessorTests PRIVATE
            CERES_EDITOR_SOURCE_ID="${CERES_EDITOR_SOURCE_ID}")

        add_test(NAME Ceres.PluginProcessor COMMAND CeresPluginProcessorTests)
        set_tests_properties(Ceres.PluginProcessor PROPERTIES TIMEOUT 300)

        # A fixed sample of the U4 matrix at one rate and block size per case;
        # the main build's nightly shards cover every case at all nine.
        add_test(NAME Ceres.ParameterMatrix
                 COMMAND CeresParameterMatrixTests --rotation --shard 0/50 --jobs 4)
        set_tests_properties(Ceres.ParameterMatrix PROPERTIES TIMEOUT 1800 LABELS fuzz)

        # U11: every parameter reaches held and new notes after long play.
        add_test(NAME Ceres.ParameterReach COMMAND CeresParameterMatrixTests --reach --jobs 4)
        set_tests_properties(Ceres.ParameterReach PROPERTIES TIMEOUT 1800 LABELS unit)

        if(Python3_Interpreter_FOUND)
            add_test(NAME Ceres.EditorRender
                     COMMAND "${Python3_EXECUTABLE}" -B
                             "${CMAKE_CURRENT_SOURCE_DIR}/Tests/EditorRenderTests.py"
                             --processor-tests "$<TARGET_FILE:CeresPluginProcessorTests>")
            set_tests_properties(Ceres.EditorRender PROPERTIES TIMEOUT 600 LABELS render)
        endif()
    endif()

    # Every test carries exactly one tier label so CI selects tiers with
    # `ctest -L`; tests not labelled above are unit contracts.
    get_property(CERES_TESTS DIRECTORY PROPERTY TESTS)
    foreach(test IN LISTS CERES_TESTS)
        get_test_property(${test} LABELS test_labels)
        if(NOT test_labels)
            set_tests_properties(${test} PROPERTIES LABELS unit)
        endif()
    endforeach()
endif()
