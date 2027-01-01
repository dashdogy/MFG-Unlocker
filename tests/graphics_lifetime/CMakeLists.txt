cmake_minimum_required(VERSION 3.24)
project(GraphicsLifetimeTests LANGUAGES CXX)
enable_testing()

# CPU-only route, ownership and accounting tests. No runtime DLLs or GPU.
function(graphics_case name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../source/native")
    target_compile_features(${name} PRIVATE cxx_std_20)
    target_compile_definitions(${name} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

graphics_case(HairVertexLifetimeTests hair_vertex_tests.cpp)

# hairshare.1: DotsBuilder itself on WARP, with stand-ins for NVAPI's two calls. No NVIDIA GPU.
graphics_case(HairSharedVerticesTests hair_shared_vertices_tests.cpp)
# Exercise allocation failure without exhausting the test machine's memory.
target_compile_definitions(HairSharedVerticesTests PRIVATE MFG_HAIR_TEST_VERTEX_LIMIT=16777216)
target_sources(HairSharedVerticesTests PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../source/native/rtx_hair/dots_builder.cpp")
target_link_libraries(HairSharedVerticesTests PRIVATE d3d12 dxgi d3dcompiler)
set_tests_properties(HairSharedVerticesTests PROPERTIES SKIP_RETURN_CODE 77)
graphics_case(WitcherDeviceHandoffTests witcher_device_tests.cpp)
graphics_case(DlssgReportingTests dlssg_reporting_tests.cpp)
