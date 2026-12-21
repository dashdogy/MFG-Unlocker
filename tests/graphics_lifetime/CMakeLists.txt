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
graphics_case(WitcherDeviceHandoffTests witcher_device_tests.cpp)
graphics_case(DlssgReportingTests dlssg_reporting_tests.cpp)
