# PASS_REGULAR_EXPRESSION alone can hide a nonzero host exit. Require both
# a clean shutdown and a report from the end of the product attachment test.
set(routes "${ROUTE}")
if(ROUTE STREQUAL "optitab")
    get_filename_component(dir "${HOST}" DIRECTORY)
    file(MAKE_DIRECTORY "${dir}/MFG-Unlocker")
    file(WRITE "${dir}/OptiScaler.ini" "[FrameGen]\nFGInput=nofg\nFGOutput=nofg\n")
    file(WRITE "${dir}/MFG-Unlocker/RTX40MFG-UI.ini" "[SceneFeed]\nOptiUpscaleOnly=0\n")
    list(APPEND routes optirestart)
endif()
foreach(route IN LISTS routes)
    execute_process(COMMAND "${HOST}" "${route}" "${PRODUCT}"
        RESULT_VARIABLE result OUTPUT_VARIABLE report ERROR_VARIABLE errors
        ENCODING UTF-8 TIMEOUT 15)
    message("${report}${errors}")
    if(NOT "${result}" STREQUAL "0" OR
        NOT report MATCHES "scene startup ${route}, loaded [^\r\n]+, status v3, owner=1, duplicate=0")
        message(FATAL_ERROR "Startup verification failed for ${route}, host result ${result}")
    endif()
endforeach()
