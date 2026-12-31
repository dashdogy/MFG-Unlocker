cmake_minimum_required(VERSION 3.24)
project(SceneFeedTests LANGUAGES C CXX)
# SceneFeed Step 0. The API-free decisions on the CPU, and the census observers on a WARP device so their hooks really run.
# SceneFeed live (V1.8): its decisions on the CPU, and its observers, composer and DirectX 11 bridge on WARP devices.
# A WARP test exits 77 where WARP cannot do what the test needs on this machine; that is a skip, not a failure.
set(NATIVE "${CMAKE_CURRENT_LIST_DIR}/../../source/native")
set(SCENEFEED_DEFINITIONS UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

add_library(SceneFeedMinHook STATIC
    "${NATIVE}/third_party/minhook/src/buffer.c"
    "${NATIVE}/third_party/minhook/src/hook.c"
    "${NATIVE}/third_party/minhook/src/trampoline.c"
    "${NATIVE}/third_party/minhook/src/hde/hde64.c")
target_include_directories(SceneFeedMinHook PUBLIC "${NATIVE}/third_party/minhook/include")
target_compile_definitions(SceneFeedMinHook PRIVATE WIN32_LEAN_AND_MEAN)

# fromsoft_fps: fromsoftfps.1 (was eldenfps.1-2), the frame limit of FromSoftware's engine (Elden Ring, Sekiro) in its code.
# d3d12_bindings: d3d12taa.1, what a DirectX 12 pass reads and writes (shader declarations, root signatures).
# driver_cache: slota.1, the DLSS-G seat reading NVIDIA's driver cache (driver_cache_policy.h).
# engine_fingerprint: discovery.1, which engine a game is built on (engine_fingerprint.h), on example game layouts.
# game_inputs: V1.8, the game's FSR / XeSS / XeFG calls as inputs (game_inputs/game_inputs_policy.h, the declared readings).
# ue3_policy: ue3res.1, Unreal Engine 3's SETRES route read out of the code of the two XCOM 2 executables (ue3_policy.h).
# mip_bias_policy: mipbias.1, the texture mip bias while the feed's DLSS upscales and which samplers take it
# (mip_bias_policy.h).
# vulkan_camera: vkcamera.1, how a Vulkan game's camera is found and proven (vulkan_camera_policy.h).
# bridge_queue: bridgequeue.1, how many frames of a bridged DirectX 11 game may wait (bridge_queue.h).
# constant_copies: camerawrites.1, what a DirectX 11 game wrote into its constant buffers, kept by buffer (constant_copies.h).
foreach(test census_policy camera_only scene_graph live_policy fromsoft_fps d3d12_bindings driver_cache engine_fingerprint game_inputs vulkan_observer ue3_policy
        mip_bias_policy unity_urp unreal_cvars bridge_queue constant_copies vulkan_camera)
    add_executable(SceneFeed_${test}_tests ${test}_tests.cpp)
    target_compile_features(SceneFeed_${test}_tests PRIVATE cxx_std_20)
    target_include_directories(SceneFeed_${test}_tests PRIVATE "${NATIVE}")
    target_compile_definitions(SceneFeed_${test}_tests PRIVATE ${SCENEFEED_DEFINITIONS})
    target_compile_options(SceneFeed_${test}_tests PRIVATE /W4 /WX /utf-8)
endforeach()

# strayfg.1: which files beside a game say that it has frame generation of its own (game_files.h).
add_executable(SceneFeedGameFiles game_files_tests.cpp)
target_compile_features(SceneFeedGameFiles PRIVATE cxx_std_20)
target_include_directories(SceneFeedGameFiles PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedGameFiles PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedGameFiles PRIVATE /W4 /utf-8)

# fromsoftres.5: FromSoftware's engine route itself, against a stand-in for the engine in the test's process.
add_executable(SceneFeedFromSoftScreen fromsoft_screen_tests.cpp "${NATIVE}/scene_feed/fromsoft_screen.cpp")
target_compile_features(SceneFeedFromSoftScreen PRIVATE cxx_std_20)
target_include_directories(SceneFeedFromSoftScreen PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedFromSoftScreen PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedFromSoftScreen PRIVATE /W4 /utf-8)
# sekirores.1: the generation before Elden Ring's (Sekiro).
add_executable(SceneFeedFromSoftOlder fromsoft_older_tests.cpp "${NATIVE}/scene_feed/fromsoft_screen.cpp")
target_compile_features(SceneFeedFromSoftOlder PRIVATE cxx_std_20)
target_include_directories(SceneFeedFromSoftOlder PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedFromSoftOlder PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedFromSoftOlder PRIVATE /W4 /utf-8)

add_executable(SceneFeedCensusD3D11Warp census_warp_test.cpp "${NATIVE}/scene_feed/census_d3d11.cpp")
target_compile_features(SceneFeedCensusD3D11Warp PRIVATE cxx_std_20)
target_include_directories(SceneFeedCensusD3D11Warp PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedCensusD3D11Warp PRIVATE ${SCENEFEED_DEFINITIONS} MFG_SCENEFEED_TESTING=1)
target_compile_options(SceneFeedCensusD3D11Warp PRIVATE /utf-8)
target_link_libraries(SceneFeedCensusD3D11Warp PRIVATE SceneFeedMinHook d3d11 dxgi d3dcompiler)

add_executable(SceneFeedCensusD3D12Warp census_d3d12_warp_test.cpp "${NATIVE}/scene_feed/census_d3d12.cpp")
target_compile_features(SceneFeedCensusD3D12Warp PRIVATE cxx_std_20)
target_include_directories(SceneFeedCensusD3D12Warp PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedCensusD3D12Warp PRIVATE ${SCENEFEED_DEFINITIONS} MFG_SCENEFEED_TESTING=1)
target_compile_options(SceneFeedCensusD3D12Warp PRIVATE /utf-8)
target_link_libraries(SceneFeedCensusD3D12Warp PRIVATE SceneFeedMinHook d3d12 dxgi d3dcompiler)

include("${NATIVE}/scene_feed/shaders.cmake")

# name, test source, module source, libraries
function(scenefeed_live_warp name test module)
    add_executable(${name} ${test} "${NATIVE}/scene_feed/${module}")
    scenefeed_use_shaders(${name})
    target_compile_features(${name} PRIVATE cxx_std_20)
    target_include_directories(${name} PRIVATE "${NATIVE}")
    target_compile_definitions(${name} PRIVATE ${SCENEFEED_DEFINITIONS} MFG_SCENEFEED_TESTING=1)
    target_compile_options(${name} PRIVATE /utf-8)
    target_link_libraries(${name} PRIVATE ${ARGN})
endfunction()
scenefeed_live_warp(SceneFeedLiveD3D11Warp live_d3d11_warp_test.cpp live_d3d11.cpp SceneFeedMinHook d3d11 dxgi d3dcompiler)
scenefeed_live_warp(SceneFeedLiveD3D12Warp live_d3d12_warp_test.cpp live_d3d12.cpp SceneFeedMinHook d3d12 dxgi d3dcompiler)
scenefeed_live_warp(SceneFeedLiveBridgeWarp live_bridge_warp_test.cpp live_bridge.cpp SceneFeedMinHook d3d11 d3d12 dxgi)
target_sources(SceneFeedLiveBridgeWarp PRIVATE "${NATIVE}/scene_feed/output_gamma.cpp")  # gammaramp.1
target_sources(SceneFeedLiveBridgeWarp PRIVATE "${NATIVE}/scene_feed/bridge_back.cpp")   # V1.8.1: its DirectX 12 half
scenefeed_live_warp(SceneFeedLiveComposeWarp live_compose_warp_test.cpp live_compose.cpp d3d12 dxgi)
# layerview.1: the layer view drawn over a frame on WARP, every view read back (layer_view_warp_test.cpp).
scenefeed_live_warp(SceneFeedLayerViewWarp layer_view_warp_test.cpp layer_view.cpp d3d12 dxgi)
# motiontests.1: which texture is taken for a game's vectors, and how far off the motion of what moves of itself is, against a
# made scene whose motion is known (motion_truth_warp_test.cpp, truth_scene.h). By hand with --targets: also fails on what is
# still to come.
scenefeed_live_warp(SceneFeedMotionTruthWarp motion_truth_warp_test.cpp live_compose.cpp d3d12 dxgi)
# Exercise the host's widget and completion API with scripted CPU callbacks.
add_executable(SceneFeedOptiControls opti_controls_tests.cpp)
target_compile_features(SceneFeedOptiControls PRIVATE cxx_std_20)
target_include_directories(SceneFeedOptiControls PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedOptiControls PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedOptiControls PRIVATE /W4 /WX /utf-8)
# optiinput.1: OptiScaler's FG input, its DirectX 11 side across a shared fence (live_opti.cpp).
scenefeed_live_warp(SceneFeedLiveOptiWarp live_opti_warp_test.cpp live_opti.cpp d3d11 d3d12 dxgi)

enable_testing()
include("${NATIVE}/scene_feed/unity/managed.cmake")
# dlss11input.1: a DirectX 11 game's own DLSS call, read on WARP textures (game_inputs/dlss11.h; NGX's headers only).
if(STREAMLINE_ROOT)
    add_executable(SceneFeedDlss11Inputs dlss11_inputs_tests.cpp)
    target_compile_features(SceneFeedDlss11Inputs PRIVATE cxx_std_20)
    target_compile_definitions(SceneFeedDlss11Inputs PRIVATE ${SCENEFEED_DEFINITIONS})
    target_include_directories(SceneFeedDlss11Inputs PRIVATE "${NATIVE}" "${STREAMLINE_ROOT}/external/ngx-sdk/include")
    target_compile_options(SceneFeedDlss11Inputs PRIVATE /utf-8)
    target_link_libraries(SceneFeedDlss11Inputs PRIVATE d3d11)
    add_test(NAME scenefeed-dlss11-inputs COMMAND SceneFeedDlss11Inputs)
endif()
# pclping.1: the frame a latency tool's ping is answered on (latency_ping.h).
add_executable(SceneFeedLatencyPing latency_ping_tests.cpp)
target_compile_features(SceneFeedLatencyPing PRIVATE cxx_std_20)
target_include_directories(SceneFeedLatencyPing PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedLatencyPing PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedLatencyPing PRIVATE /W4 /WX /utf-8)
add_test(NAME scenefeed-latency-ping COMMAND SceneFeedLatencyPing)
add_executable(SceneFeedOptiFactory opti_factory_tests.cpp)
target_compile_features(SceneFeedOptiFactory PRIVATE cxx_std_20)
target_include_directories(SceneFeedOptiFactory PRIVATE "${NATIVE}")
target_compile_definitions(SceneFeedOptiFactory PRIVATE ${SCENEFEED_DEFINITIONS})
target_compile_options(SceneFeedOptiFactory PRIVATE /W4 /WX /utf-8)
target_link_libraries(SceneFeedOptiFactory PRIVATE SceneFeedMinHook)
add_test(NAME scenefeed-opti-factory COMMAND SceneFeedOptiFactory)
# Use the same NGX declarations as the product. No provider DLL or graphics card required.
set(STREAMLINE_ROOT "" CACHE PATH "Optional Streamline SDK for the upstream OptiScaler NGX test")
if(STREAMLINE_ROOT)
    scenefeed_live_warp(SceneFeedOptiNgxWarp opti_ngx_warp_test.cpp opti_ngx.cpp d3d12 dxgi)
    # This host is an executable. Visual Studio treats a .def added as
    # an executable source as a non-build item, so pass it to LINK directly.
    target_link_options(SceneFeedOptiNgxWarp PRIVATE "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/opti_ngx_warp.def")
    set_property(TARGET SceneFeedOptiNgxWarp APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/opti_ngx_warp.def")
    target_include_directories(SceneFeedOptiNgxWarp PRIVATE "${STREAMLINE_ROOT}/external/ngx-sdk/include")
    add_test(NAME scenefeed-opti-ngx-warp COMMAND SceneFeedOptiNgxWarp)
    set_tests_properties(scenefeed-opti-ngx-warp PROPERTIES SKIP_RETURN_CODE 77)
endif()
add_test(NAME scenefeed-census-policy COMMAND SceneFeed_census_policy_tests)
add_test(NAME scenefeed-camera-only COMMAND SceneFeed_camera_only_tests)
add_test(NAME scenefeed-census-d3d11-warp COMMAND SceneFeedCensusD3D11Warp)
add_test(NAME scenefeed-census-d3d12-warp COMMAND SceneFeedCensusD3D12Warp)
add_test(NAME scenefeed-live-policy COMMAND SceneFeed_live_policy_tests)
add_test(NAME scenefeed-unity-urp COMMAND SceneFeed_unity_urp_tests)
add_test(NAME scenefeed-render-graph COMMAND SceneFeed_scene_graph_tests)
add_test(NAME scenefeed-fromsoft-fps COMMAND SceneFeed_fromsoft_fps_tests)
add_test(NAME scenefeed-fromsoft-screen COMMAND SceneFeedFromSoftScreen)
add_test(NAME scenefeed-fromsoft-older COMMAND SceneFeedFromSoftOlder)
add_test(NAME scenefeed-d3d12-bindings COMMAND SceneFeed_d3d12_bindings_tests)
add_test(NAME scenefeed-driver-cache COMMAND SceneFeed_driver_cache_tests)
add_test(NAME scenefeed-engine-fingerprint COMMAND SceneFeed_engine_fingerprint_tests)
add_test(NAME scenefeed-game-files COMMAND SceneFeedGameFiles)
add_test(NAME scenefeed-game-inputs COMMAND SceneFeed_game_inputs_tests)
add_test(NAME scenefeed-vulkan-observer COMMAND SceneFeed_vulkan_observer_tests)
add_test(NAME scenefeed-vulkan-camera COMMAND SceneFeed_vulkan_camera_tests)
add_test(NAME scenefeed-ue3-policy COMMAND SceneFeed_ue3_policy_tests)
add_test(NAME scenefeed-mip-bias-policy COMMAND SceneFeed_mip_bias_policy_tests)
add_test(NAME scenefeed-bridge-queue COMMAND SceneFeed_bridge_queue_tests)
add_test(NAME scenefeed-constant-copies COMMAND SceneFeed_constant_copies_tests)
add_test(NAME scenefeed-unreal-cvars COMMAND SceneFeed_unreal_cvars_tests)
add_test(NAME scenefeed-live-d3d11-warp COMMAND SceneFeedLiveD3D11Warp)
# Unity creates its Direct3D 11 device single-threaded: no deferred context, the depth pass runs on the immediate one.
add_test(NAME scenefeed-live-d3d11-warp-single-threaded COMMAND SceneFeedLiveD3D11Warp --single-threaded)
# The debug layer checks every barrier the observer recorded against the state its texture was really in.
add_test(NAME scenefeed-live-d3d12-warp COMMAND SceneFeedLiveD3D12Warp)
add_test(NAME scenefeed-live-d3d12-warp-debug-layer COMMAND SceneFeedLiveD3D12Warp --debug-layer)
add_test(NAME scenefeed-live-bridge-warp COMMAND SceneFeedLiveBridgeWarp)
# V1.8.1: the Vulkan front between a real Vulkan device and DirectX 12 on the same graphics card. There is no software
# Vulkan on Windows, so this one uses the card; it exits 77 where there is none.
set(VULKAN_INCLUDE_DIR "" CACHE PATH "Optional Vulkan SDK headers for the Vulkan front's test")
if(EXISTS "${VULKAN_INCLUDE_DIR}/vulkan/vulkan.h")
    scenefeed_live_warp(SceneFeedVulkanFrontGpu vulkan_front_gpu_test.cpp vulkan_front.cpp d3d12 dxgi)
    target_sources(SceneFeedVulkanFrontGpu PRIVATE "${NATIVE}/scene_feed/bridge_back.cpp" "${NATIVE}/scene_feed/vulkan_input_ring.cpp" "${NATIVE}/scene_feed/vulkan_observer.cpp"
        "${NATIVE}/scene_feed/vulkan_camera.cpp")
    # The input copy's shader, as the product compiles it: the same SDK's glslangValidator, its output pinned.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${NATIVE}/xess/vulkan/generate_vk_input_shaders.py"
        --glslang "${VULKAN_INCLUDE_DIR}/../Bin/glslangValidator.exe" --source "${NATIVE}" --output "${CMAKE_CURRENT_BINARY_DIR}/vulkan_generated"
        COMMAND_ERROR_IS_FATAL ANY)
    target_include_directories(SceneFeedVulkanFrontGpu PRIVATE "${VULKAN_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/vulkan_generated")
    if(STREAMLINE_ROOT)
        add_executable(SceneFeedVulkanDlssParameters vulkan_dlss_parameters_tests.cpp)
        target_compile_features(SceneFeedVulkanDlssParameters PRIVATE cxx_std_20)
        target_compile_definitions(SceneFeedVulkanDlssParameters PRIVATE ${SCENEFEED_DEFINITIONS})
        target_include_directories(SceneFeedVulkanDlssParameters PRIVATE "${NATIVE}" "${VULKAN_INCLUDE_DIR}" "${STREAMLINE_ROOT}/external/ngx-sdk/include")
        add_test(NAME scenefeed-vulkan-dlss-parameters COMMAND SceneFeedVulkanDlssParameters)
    endif()
    # vkcamera.1: every way a Vulkan game can hand its camera over, by a made-up game. No device and no graphics card.
    add_executable(SceneFeedVulkanCameraRoutes vulkan_camera_routes_tests.cpp "${NATIVE}/scene_feed/vulkan_camera.cpp")
    target_compile_features(SceneFeedVulkanCameraRoutes PRIVATE cxx_std_20)
    target_compile_definitions(SceneFeedVulkanCameraRoutes PRIVATE ${SCENEFEED_DEFINITIONS})
    target_include_directories(SceneFeedVulkanCameraRoutes PRIVATE "${NATIVE}" "${VULKAN_INCLUDE_DIR}")
    target_compile_options(SceneFeedVulkanCameraRoutes PRIVATE /W4 /WX /utf-8)
    add_test(NAME scenefeed-vulkan-camera-routes COMMAND SceneFeedVulkanCameraRoutes)
    add_test(NAME scenefeed-vulkan-front-gpu COMMAND SceneFeedVulkanFrontGpu)
    set_tests_properties(scenefeed-vulkan-front-gpu PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
endif()
add_test(NAME scenefeed-live-compose-warp COMMAND SceneFeedLiveComposeWarp)
add_test(NAME scenefeed-vector-choice-warp COMMAND SceneFeedMotionTruthWarp --choice)
add_test(NAME scenefeed-moving-things-warp COMMAND SceneFeedMotionTruthWarp --moving)
# movers.2: with the motion measured where the composed one does not explain the picture.
add_test(NAME scenefeed-measured-motion-warp COMMAND SceneFeedMotionTruthWarp --measured)
# What it costs, on the graphics card: only by its name, on an idle machine.
add_test(NAME scenefeed-measured-motion-cost COMMAND SceneFeedMotionTruthWarp --cost)
set_tests_properties(scenefeed-measured-motion-cost PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
# With the debug layer where it is installed: every barrier the view records is checked.
add_test(NAME scenefeed-layer-view-warp COMMAND SceneFeedLayerViewWarp)
add_test(NAME scenefeed-opti-controls COMMAND SceneFeedOptiControls)
add_test(NAME scenefeed-live-opti-warp COMMAND SceneFeedLiveOptiWarp)
set_tests_properties(scenefeed-live-d3d11-warp scenefeed-live-d3d11-warp-single-threaded scenefeed-live-d3d12-warp
    scenefeed-live-d3d12-warp-debug-layer scenefeed-live-bridge-warp scenefeed-live-compose-warp scenefeed-layer-view-warp
    scenefeed-live-opti-warp scenefeed-vector-choice-warp scenefeed-moving-things-warp
    scenefeed-measured-motion-warp PROPERTIES SKIP_RETURN_CODE 77)

# A normal source-only configure still needs no product. Deployment checks
# stage the exact unified binary away from any live game or user settings.
set(MFG_UNIFIED_DLL "" CACHE FILEPATH "Optional verified x64 RTXMFGUnified build for the game entry point tests")
if(MFG_UNIFIED_DLL)
    if(NOT IS_ABSOLUTE "${MFG_UNIFIED_DLL}" OR NOT EXISTS "${MFG_UNIFIED_DLL}" OR IS_DIRECTORY "${MFG_UNIFIED_DLL}")
        message(FATAL_ERROR "Expected an absolute file for MFG_UNIFIED_DLL")
    endif()
    # Match independently built SM5 programs to the exact product staged for the loader tests.
    add_test(NAME scenefeed-embedded-shaders COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_LIST_DIR}/embedded_shaders_test.py" "${SCENEFEED_DXBC_DIR}" "${MFG_UNIFIED_DLL}")
    function(scene_loader route file)
        set(host SceneFeedLoader_${route})
        set(dir "${CMAKE_CURRENT_BINARY_DIR}/startup-${route}")
        get_filename_component(parent "${dir}/${file}" DIRECTORY)
        file(MAKE_DIRECTORY "${parent}")
        configure_file("${MFG_UNIFIED_DLL}" "${dir}/${file}" COPYONLY)
        add_executable(${host} scene_loader_test.cpp)
        target_compile_features(${host} PRIVATE cxx_std_20)
        target_compile_definitions(${host} PRIVATE ${SCENEFEED_DEFINITIONS})
        target_compile_options(${host} PRIVATE /W4 /WX /utf-8)
        target_include_directories(${host} PRIVATE "${NATIVE}")
        set_target_properties(${host} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${dir}/$<0:>")
        if(route STREQUAL "winmm")
            target_link_libraries(${host} PRIVATE winmm)
            target_link_options(${host} PRIVATE /INCLUDE:__imp_timeGetTime)
        elseif(route STREQUAL "dinput8")
            target_link_libraries(${host} PRIVATE dinput8)
            target_link_options(${host} PRIVATE /INCLUDE:__imp_DirectInput8Create)
        endif()
        add_test(NAME scenefeed-startup-${route} COMMAND "${CMAKE_COMMAND}"
            "-DHOST=$<TARGET_FILE:${host}>" "-DROUTE=${route}" "-DPRODUCT=${dir}/${file}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/scene_loader_check.cmake")
        set_tests_properties(scenefeed-startup-${route} PROPERTIES WORKING_DIRECTORY "${dir}" TIMEOUT 20)
    endfunction()
    scene_loader(winmm winmm.dll)
    scene_loader(dinput8 dinput8.dll)
    scene_loader(asi OptiScaler/plugins/MFGUnlocker.asi)
    # Exercise the shipped ASI with the stock menu ABI, including a restart
    # after enabling the feature. All settings stay inside the staged game.
    scene_loader(optitab OptiScaler/plugins/MFGUnlocker.asi)
    enable_language(RC)
    add_library(SceneFeedOptiHost SHARED ../release_regression/optiscaler_host_fixture.cpp
        ../release_regression/optiscaler_host_fixture.rc)
    target_include_directories(SceneFeedOptiHost PRIVATE "${NATIVE}")
    target_compile_definitions(SceneFeedOptiHost PRIVATE ${SCENEFEED_DEFINITIONS}
        OPTISCALER_FIXTURE_MENU_TAB=1 OPTISCALER_FIXTURE_SCENEFEED=1)
    target_compile_features(SceneFeedOptiHost PRIVATE cxx_std_20)
    set_target_properties(SceneFeedOptiHost PROPERTIES OUTPUT_NAME OptiScaler
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/startup-optitab/$<0:>")
    add_dependencies(SceneFeedLoader_optitab SceneFeedOptiHost)
endif()

# Optional hardware fixture. Run on NVIDIA with a 1920x1080 desktop.
scenefeed_live_warp(SceneFeedOwnerTest live_bridge_warp_test.cpp live_bridge.cpp SceneFeedMinHook d3d11 d3d12 dxgi)
target_sources(SceneFeedOwnerTest PRIVATE "${NATIVE}/scene_feed/output_gamma.cpp" "${NATIVE}/scene_feed/bridge_back.cpp")
target_compile_definitions(SceneFeedOwnerTest PRIVATE MFG_OWNER_TEST=1)
set_target_properties(SceneFeedOwnerTest PROPERTIES EXCLUDE_FROM_ALL TRUE)
