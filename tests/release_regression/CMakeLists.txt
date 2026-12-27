cmake_minimum_required(VERSION 3.24)
project(RTXMFGReleaseRegression LANGUAGES C CXX)
set(NATIVE_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../../source/native" CACHE PATH "Release native source")
set(IMGUI_ROOT "" CACHE PATH "Pinned ImGui tree for factory proxy unit tests")
if(EXISTS "${IMGUI_ROOT}/imgui.h")
    add_executable(FactoryRevisionTests factory_revision_tests.cpp)
    target_compile_features(FactoryRevisionTests PRIVATE cxx_std_20)
    target_include_directories(FactoryRevisionTests PRIVATE "${NATIVE_SOURCE}" "${IMGUI_ROOT}")
    target_compile_definitions(FactoryRevisionTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(FactoryRevisionTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    enable_testing()
    add_test(NAME FactoryRevisionTests COMMAND FactoryRevisionTests)
else()
    message(STATUS "FactoryRevisionTests omitted: set IMGUI_ROOT to the pinned ImGui tree")
endif()
add_executable(SmallStackResolverTests small_stack_resolver_tests.cpp)
target_compile_features(SmallStackResolverTests PRIVATE cxx_std_20)
target_include_directories(SmallStackResolverTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(SmallStackResolverTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(SmallStackResolverTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# V1.8.1: a DXVK runtime (version resource "DXVK", no graphics import, Vulkan resolved with GetProcAddress) and the same
# DLL without that resource.
add_library(DxvkRuntimeFixture SHARED dxvk_runtime_fixture.cpp dxvk_runtime_fixture.rc)
add_library(DxvkImpostorFixture SHARED dxvk_runtime_fixture.cpp)
add_executable(DxvkResolverTests dxvk_resolver_tests.cpp)
target_include_directories(DxvkResolverTests PRIVATE "${NATIVE_SOURCE}")
foreach(target DxvkRuntimeFixture DxvkImpostorFixture DxvkResolverTests)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
add_dependencies(DxvkResolverTests DxvkRuntimeFixture DxvkImpostorFixture)
# enginedll.1: an engine DLL that looks DirectX up itself (GitHub issue 251), one that only links D3D11, and a wrapper.
add_library(EngineLookupFixture SHARED engine_lookup_fixture.cpp)
add_library(EngineLinkedFixture SHARED engine_lookup_fixture.cpp)
target_compile_definitions(EngineLinkedFixture PRIVATE FIXTURE_LINKS_D3D11=1)
target_link_libraries(EngineLinkedFixture PRIVATE d3d11)
add_library(EngineWrapperFixture SHARED engine_lookup_fixture.cpp)
target_compile_definitions(EngineWrapperFixture PRIVATE FIXTURE_EXPORTS_FACTORY=1)
# hiddenimports.1: one that links its DirectX calls, for a protector to hide (engine_hidden_fixture.h).
add_library(EngineHiddenFixture SHARED engine_lookup_fixture.cpp)
target_compile_definitions(EngineHiddenFixture PRIVATE FIXTURE_HIDES_IMPORTS=1)
target_link_libraries(EngineHiddenFixture PRIVATE d3d11 dxgi user32)
add_executable(EngineLookupTests engine_lookup_tests.cpp)
target_include_directories(EngineLookupTests PRIVATE "${NATIVE_SOURCE}")
foreach(target EngineLookupFixture EngineLinkedFixture EngineWrapperFixture EngineHiddenFixture EngineLookupTests)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
add_dependencies(EngineLookupTests EngineLookupFixture EngineLinkedFixture EngineWrapperFixture EngineHiddenFixture)
add_executable(LogRetentionTests log_retention_tests.cpp "${NATIVE_SOURCE}/temporal_interval_trace.cpp")
target_compile_features(LogRetentionTests PRIVATE cxx_std_20)
target_include_directories(LogRetentionTests PRIVATE "${NATIVE_SOURCE}" "${STREAMLINE_ROOT}/external/ngx-sdk/include")
target_compile_definitions(LogRetentionTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(LogRetentionTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_library(EngineFactoryFixture SHARED engine_factory_fixture.cpp)
target_compile_features(EngineFactoryFixture PRIVATE cxx_std_20)
target_link_libraries(EngineFactoryFixture PRIVATE d3d12 dxgi)
target_compile_definitions(EngineFactoryFixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
add_executable(EngineFactoryTests engine_factory_tests.cpp)
target_compile_features(EngineFactoryTests PRIVATE cxx_std_20)
target_include_directories(EngineFactoryTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(EngineFactoryTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(EngineFactoryTests PRIVATE EngineFactoryFixture)
set_target_properties(EngineFactoryFixture EngineFactoryTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_executable(StatusTransportTests status_transport_tests.cpp)
target_compile_features(StatusTransportTests PRIVATE cxx_std_20)
target_include_directories(StatusTransportTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(StatusTransportTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(StatusTransportTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_library(ScopedCallerFixture SHARED scoped_caller_fixture.cpp "${NATIVE_SOURCE}/caller_scoped_import.cpp"
    "${NATIVE_SOURCE}/third_party/minhook/src/hook.c" "${NATIVE_SOURCE}/third_party/minhook/src/buffer.c"
    "${NATIVE_SOURCE}/third_party/minhook/src/trampoline.c" "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
target_compile_features(ScopedCallerFixture PRIVATE cxx_std_20)
target_compile_definitions(ScopedCallerFixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(ScopedCallerFixture PRIVATE "${NATIVE_SOURCE}" "${NATIVE_SOURCE}/third_party/minhook/include")
target_link_libraries(ScopedCallerFixture PRIVATE user32 dxgi)
add_executable(ScopedFactoryTests scoped_factory_tests.cpp)
target_compile_features(ScopedFactoryTests PRIVATE cxx_std_20)
target_include_directories(ScopedFactoryTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(ScopedFactoryTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ScopedFactoryTests PRIVATE dxgi user32)
set_target_properties(ScopedFactoryTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_executable(ScopedImportTests scoped_import_tests.cpp)
target_compile_features(ScopedImportTests PRIVATE cxx_std_20)
set_target_properties(ScopedCallerFixture ScopedImportTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(STREAMLINE_ROOT "" CACHE PATH "Pinned Streamline SDK 2.14.1")
set(VULKAN_INCLUDE_DIR "" CACHE PATH "Pinned Vulkan SDK headers")
set(VULKAN_LIBRARY "" CACHE FILEPATH "Pinned Vulkan loader import library")
# dmfgmax.2: the live Dynamic MFG limit decodes the pinned SDK's sl.dlss_g images (bin/x64 and its development build).
add_executable(DynamicAvailabilityTests dynamic_availability_tests.cpp
    "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
target_compile_features(DynamicAvailabilityTests PRIVATE cxx_std_20)
target_include_directories(DynamicAvailabilityTests PRIVATE "${NATIVE_SOURCE}")
file(TO_CMAKE_PATH "${STREAMLINE_ROOT}" MFG_TEST_STREAMLINE_ROOT_PATH)
target_compile_definitions(DynamicAvailabilityTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    "MFG_TEST_STREAMLINE_ROOT=\"${MFG_TEST_STREAMLINE_ROOT_PATH}\"")
set_target_properties(DynamicAvailabilityTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# keybinds.1: the Keybinds tab's saved form and mode selection.
add_executable(KeybindsPolicyTests keybinds_policy_tests.cpp)
target_compile_features(KeybindsPolicyTests PRIVATE cxx_std_20)
target_include_directories(KeybindsPolicyTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(KeybindsPolicyTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(KeybindsPolicyTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# menuinput.1: what the game reads through DirectInput and raw input while the menu holds input.
add_executable(MenuInputGateTests menu_input_gate_tests.cpp)
target_compile_features(MenuInputGateTests PRIVATE cxx_std_20)
target_include_directories(MenuInputGateTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(MenuInputGateTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(MenuInputGateTests PRIVATE user32)
set_target_properties(MenuInputGateTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# overlayhooks.1: the gate itself, alone and beside another overlay that checks its hooks on the same entries.
add_executable(MenuInputHookTests menu_input_hook_tests.cpp "${NATIVE_SOURCE}/menu_input_gate.cpp"
    "${NATIVE_SOURCE}/third_party/minhook/src/hook.c" "${NATIVE_SOURCE}/third_party/minhook/src/buffer.c"
    "${NATIVE_SOURCE}/third_party/minhook/src/trampoline.c" "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
target_compile_features(MenuInputHookTests PRIVATE cxx_std_20)
target_include_directories(MenuInputHookTests PRIVATE "${NATIVE_SOURCE}" "${NATIVE_SOURCE}/third_party/minhook/include")
target_compile_definitions(MenuInputHookTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(MenuInputHookTests PRIVATE user32)
set_target_properties(MenuInputHookTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# displayscaling.1: real pixels for a program that does not know display scaling.
add_executable(DisplayScalingTests display_scaling_tests.cpp)
target_compile_features(DisplayScalingTests PRIVATE cxx_std_20)
target_include_directories(DisplayScalingTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(DisplayScalingTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(DisplayScalingTests PRIVATE user32)
set_target_properties(DisplayScalingTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# vkmenu.1: Vulkan V-Sync present-mode status and the DLSS-G presented-frame rate.
add_executable(VulkanMenuStatusTests vulkan_menu_status_tests.cpp "${NATIVE_SOURCE}/vsync_control.cpp")
target_compile_features(VulkanMenuStatusTests PRIVATE cxx_std_20)
target_include_directories(VulkanMenuStatusTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(VulkanMenuStatusTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(VulkanMenuStatusTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_executable(StartupDefaultsTests startup_defaults_tests.cpp)
target_compile_features(StartupDefaultsTests PRIVATE cxx_std_20)
target_include_directories(StartupDefaultsTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(StartupDefaultsTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(StartupDefaultsTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_executable(GpuNameStartupTests gpu_name_startup_tests.cpp)
target_compile_features(GpuNameStartupTests PRIVATE cxx_std_20)
target_include_directories(GpuNameStartupTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(GpuNameStartupTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(GpuNameStartupTests PRIVATE dxgi)
set_target_properties(GpuNameStartupTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# diag.1: beta session diagnostics (crash and exit records) from child processes of the harness.
add_executable(SessionDiagnosticsTests session_diagnostics_tests.cpp)
target_compile_features(SessionDiagnosticsTests PRIVATE cxx_std_20)
target_include_directories(SessionDiagnosticsTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(SessionDiagnosticsTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(SessionDiagnosticsTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# OptiScaler stand-in (version-resource identity + NGX facade + plugin loader)
# and a fakenvapi stand-in without that identity.
add_library(OptiScalerHostFixture SHARED optiscaler_host_fixture.cpp optiscaler_host_fixture.rc)
add_library(FakeNvapiFixture SHARED optiscaler_host_fixture.cpp)
target_compile_definitions(FakeNvapiFixture PRIVATE OPTISCALER_FIXTURE_NO_IDENTITY=1)
# menutab.1: the host stand-in that also offers OptiScaler's plugin tab API.
add_library(OptiScalerMenuTabFixture SHARED optiscaler_host_fixture.cpp optiscaler_host_fixture.rc)
target_compile_definitions(OptiScalerMenuTabFixture PRIVATE OPTISCALER_FIXTURE_MENU_TAB=1)
target_include_directories(OptiScalerMenuTabFixture PRIVATE "${NATIVE_SOURCE}")
foreach(target OptiScalerHostFixture FakeNvapiFixture OptiScalerMenuTabFixture)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
add_executable(OptiScalerHostTests optiscaler_host_tests.cpp)
target_compile_features(OptiScalerHostTests PRIVATE cxx_std_20)
target_include_directories(OptiScalerHostTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(OptiScalerHostTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(OptiScalerHostTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_dependencies(OptiScalerHostTests OptiScalerHostFixture FakeNvapiFixture OptiScalerMenuTabFixture)
# xefgmenu.1: with the XeSS SDK 3.0.2 headers the stand-in also builds OptiScaler's XeFG output swapchain
# (the optiscaler-xefg-output* cases) and its DXGI factory hook.
set(XESS_SDK_ROOT "" CACHE PATH "XeSS SDK 3.0.2 (inc/xess_fg) for the OptiScaler XeFG output cases")
if(EXISTS "${XESS_SDK_ROOT}/inc/xess_fg/xefg_swapchain_d3d12.h")
    target_sources(OptiScalerHostFixture PRIVATE
        "${NATIVE_SOURCE}/third_party/minhook/src/hook.c" "${NATIVE_SOURCE}/third_party/minhook/src/buffer.c"
        "${NATIVE_SOURCE}/third_party/minhook/src/trampoline.c" "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
    target_compile_features(OptiScalerHostFixture PRIVATE cxx_std_20)
    target_compile_definitions(OptiScalerHostFixture PRIVATE OPTISCALER_FIXTURE_XEFG=1)
    target_include_directories(OptiScalerHostFixture PRIVATE "${XESS_SDK_ROOT}/inc" "${NATIVE_SOURCE}/third_party/minhook/include")
    target_compile_definitions(OptiScalerHostTests PRIVATE OPTISCALER_FIXTURE_XEFG=1)
endif()
foreach(target VulkanMenuTests VulkanDynamicMenuTests VulkanStreamlineMenuTests VulkanMixedMenuTests)
    add_executable(${target} vulkan_menu_tests.cpp)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_include_directories(${target} PRIVATE "${NATIVE_SOURCE}" "${VULKAN_INCLUDE_DIR}")
    target_include_directories(${target} PRIVATE "${STREAMLINE_ROOT}/include")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN VK_USE_PLATFORM_WIN32_KHR=1)
    set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
target_link_libraries(VulkanMenuTests PRIVATE "${VULKAN_LIBRARY}")
target_compile_definitions(VulkanDynamicMenuTests PRIVATE VK_NO_PROTOTYPES=1 MFG_VK_DYNAMIC=1)
target_compile_definitions(VulkanStreamlineMenuTests PRIVATE VK_NO_PROTOTYPES=1 MFG_VK_DYNAMIC=1 MFG_VK_STREAMLINE=1)
target_compile_definitions(VulkanMixedMenuTests PRIVATE VK_NO_PROTOTYPES=1 MFG_VK_DYNAMIC=1 MFG_VK_STREAMLINE=1 MFG_VK_MIXED=1)
add_executable(ProviderGateTests provider_gate_tests.cpp "${NATIVE_SOURCE}/dlssg_provider_policy.cpp")
target_compile_features(ProviderGateTests PRIVATE cxx_std_20)
target_include_directories(ProviderGateTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(ProviderGateTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ProviderGateTests PRIVATE version d3d12 dxgi)
set_target_properties(ProviderGateTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(NvidiaPolicyTests nvidia_policy_tests.cpp "${NATIVE_SOURCE}/nvidia_mfg_policy.cpp"
    "${NATIVE_SOURCE}/optiscaler_host.cpp")
target_compile_features(NvidiaPolicyTests PRIVATE cxx_std_20)
target_include_directories(NvidiaPolicyTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(NvidiaPolicyTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(NvidiaPolicyTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# A DLSS-G wrapper stand-in with one recognized maximum clamp (OptiScaler's
# private Streamline order: the clamp must be patched before slSetD3DDevice).
enable_language(ASM_MASM)
add_library(MaximumClampFixture SHARED maximum_clamp_fixture.cpp maximum_clamp_fixture.asm)
target_compile_features(MaximumClampFixture PRIVATE cxx_std_20)
set_target_properties(MaximumClampFixture PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_dependencies(OptiScalerHostTests MaximumClampFixture)
add_library(ControlWrapperFixture SHARED control_wrapper_fixture.cpp)
target_compile_features(ControlWrapperFixture PRIVATE cxx_std_20)
target_include_directories(ControlWrapperFixture PRIVATE "${STREAMLINE_ROOT}/include")

add_executable(ControlResolverTests control_resolver_tests.cpp)
target_compile_features(ControlResolverTests PRIVATE cxx_std_20)
target_compile_definitions(ControlResolverTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(ControlResolverTests PRIVATE "${NATIVE_SOURCE}" "${STREAMLINE_ROOT}/include")
set_target_properties(ControlWrapperFixture ControlResolverTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(PluginProbeLifetimeTests plugin_probe_lifetime_tests.cpp
    "${NATIVE_SOURCE}/ampere_wrapper_capacity.cpp"
    "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
target_compile_features(PluginProbeLifetimeTests PRIVATE cxx_std_20)
target_compile_definitions(PluginProbeLifetimeTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(PluginProbeLifetimeTests PRIVATE "${NATIVE_SOURCE}")
set_target_properties(PluginProbeLifetimeTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(SlInitFixture SHARED slinit_fixture.cpp slinit_fixture.def)
target_compile_features(SlInitFixture PRIVATE cxx_std_20)
target_compile_definitions(SlInitFixture PRIVATE SL_INTERPOSER UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(SlInitFixture PRIVATE "${STREAMLINE_ROOT}/include")
set_target_properties(SlInitFixture PROPERTIES OUTPUT_NAME "sl.interposer" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# Same fixture with the real interposer's hotpatchable slInit entry, built into
# a hotpatch/ subdirectory so both can be named sl.interposer.dll.
enable_language(ASM_MASM)
add_library(SlInitHotpatchFixture SHARED slinit_fixture.cpp slinit_fixture_hotpatch.asm slinit_fixture_hotpatch.def)
target_compile_features(SlInitHotpatchFixture PRIVATE cxx_std_20)
target_compile_definitions(SlInitHotpatchFixture PRIVATE SL_INTERPOSER FIXTURE_HOTPATCH_SLINIT UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(SlInitHotpatchFixture PRIVATE "${STREAMLINE_ROOT}/include")
set_target_properties(SlInitHotpatchFixture PROPERTIES OUTPUT_NAME "sl.interposer"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/hotpatch"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/hotpatch"
    PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/hotpatch"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# sl1pass.1: a Streamline 1.x shaped interposer (Dead Space, A Plague Tale: Requiem), built into a streamline1/
# subdirectory so it can be named sl.interposer.dll as well.
add_library(StreamlineOneFixture SHARED streamline_one_fixture.cpp)
target_compile_features(StreamlineOneFixture PRIVATE cxx_std_20)
target_compile_definitions(StreamlineOneFixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(StreamlineOneFixture PROPERTIES OUTPUT_NAME "sl.interposer"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/streamline1"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/streamline1"
    PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/streamline1"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_executable(StreamlineOneTests streamline_one_tests.cpp)
target_compile_features(StreamlineOneTests PRIVATE cxx_std_20)
target_include_directories(StreamlineOneTests PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(StreamlineOneTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(StreamlineOneTests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_dependencies(StreamlineOneTests StreamlineOneFixture)

# Dying Light 2 / The Beast renderer model: a DLL that statically imports slInit
# and resolves the interposer factory exports itself (host), and the same model
# resolving slInit dynamically (not a host).
add_library(RendererHostFixture SHARED renderer_host_fixture.cpp)
target_compile_definitions(RendererHostFixture PRIVATE FIXTURE_STATIC_SLINIT=1)
target_link_libraries(RendererHostFixture PRIVATE SlInitFixture)
add_library(RendererDynamicFixture SHARED renderer_host_fixture.cpp)
target_compile_definitions(RendererDynamicFixture PRIVATE FIXTURE_STATIC_SLINIT=0)
foreach(target RendererHostFixture RendererDynamicFixture)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(${target} PRIVATE "${STREAMLINE_ROOT}/include")
    set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()

add_executable(ReleaseLoadCheck loader_tests.cpp)
target_compile_features(ReleaseLoadCheck PRIVATE cxx_std_20)
target_include_directories(ReleaseLoadCheck PRIVATE "${NATIVE_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(ReleaseLoadCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ReleaseLoadCheck PRIVATE dinput8 dxguid)
set_target_properties(ReleaseLoadCheck PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Gears of War E-Day model (Themida): import descriptors without
# OriginalFirstThunk. The post-build step rewrites the linked executable.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_executable(ThemidaImportHost themida_import_host.cpp)
target_compile_features(ThemidaImportHost PRIVATE cxx_std_20)
target_include_directories(ThemidaImportHost PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(ThemidaImportHost PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ThemidaImportHost PRIVATE version)
set_target_properties(ThemidaImportHost PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_custom_command(TARGET ThemidaImportHost POST_BUILD
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/zero_import_names.py"
        "$<TARGET_FILE:ThemidaImportHost>"
    VERBATIM)

# shadPS4 model: mincore comes before the default libraries, so GetProcAddress is imported from the library-loader
# API-set contract and no KERNEL32.dll descriptor provides it. version comes first to keep the proxy's static import.
add_executable(ApiSetImportHost api_set_import_host.cpp)
target_compile_features(ApiSetImportHost PRIVATE cxx_std_20)
target_include_directories(ApiSetImportHost PRIVATE "${NATIVE_SOURCE}")
target_compile_definitions(ApiSetImportHost PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ApiSetImportHost PRIVATE version mincore)
set_target_properties(ApiSetImportHost PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(ExistingOverlayFixture SHARED overlay_fixture.cpp
    "${NATIVE_SOURCE}/third_party/minhook/src/hook.c"
    "${NATIVE_SOURCE}/third_party/minhook/src/buffer.c"
    "${NATIVE_SOURCE}/third_party/minhook/src/trampoline.c"
    "${NATIVE_SOURCE}/third_party/minhook/src/hde/hde64.c")
target_include_directories(ExistingOverlayFixture PRIVATE "${NATIVE_SOURCE}/third_party/minhook/include")
target_compile_features(ExistingOverlayFixture PRIVATE cxx_std_20)
target_compile_definitions(ExistingOverlayFixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ExistingOverlayFixture PRIVATE d3d12 dxgi user32)
set_target_properties(ExistingOverlayFixture PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(WarpPresentHarness warp_present_harness.cpp)
target_compile_features(WarpPresentHarness PRIVATE cxx_std_20)
target_include_directories(WarpPresentHarness PRIVATE "${NATIVE_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(WarpPresentHarness PRIVATE "${STREAMLINE_ROOT}/include")
target_compile_definitions(WarpPresentHarness PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(WarpPresentHarness PRIVATE d3d12 dxgi user32 dwmapi dinput8 dxguid EngineFactoryFixture)
set_target_properties(WarpPresentHarness PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# dx11menu.1: DirectX 11 games. Its own executable, which like a DirectX 11 game's links no D3D12 creation (d3d11,
# d3d12 and d3dcompiler_47 are resolved at run time).
# earlyparent.1: D3D11LinkedPresentHarness is the same source with D3D11CreateDevice linked, as God of War links it.
add_executable(D3D11PresentHarness d3d11_present_harness.cpp)
add_executable(D3D11LinkedPresentHarness d3d11_present_harness.cpp)
target_compile_definitions(D3D11LinkedPresentHarness PRIVATE MFG_HARNESS_LINKS_D3D11=1)
target_link_libraries(D3D11LinkedPresentHarness PRIVATE d3d11)
foreach(target D3D11PresentHarness D3D11LinkedPresentHarness)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_include_directories(${target} PRIVATE "${NATIVE_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(${target} PRIVATE dxgi user32)
    add_dependencies(${target} EngineLookupFixture EngineLinkedFixture EngineHiddenFixture)
endforeach()
set_target_properties(D3D11LinkedPresentHarness PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# packeddx11.1: run.py puts it beside that harness as dxgi.dll.
add_library(ReShadeDxgiFixture SHARED reshade_dxgi_fixture.cpp)
target_compile_features(ReShadeDxgiFixture PRIVATE cxx_std_20)
target_compile_definitions(ReShadeDxgiFixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(ReShadeDxgiFixture PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_dependencies(D3D11LinkedPresentHarness ReShadeDxgiFixture)
set_target_properties(D3D11PresentHarness PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
