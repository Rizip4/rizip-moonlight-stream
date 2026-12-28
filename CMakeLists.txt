cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

set(CMAKE_C_STANDARD 11)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS_OVERRIDE OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE_BACKUP ${CMAKE_POSITION_INDEPENDENT_CODE})
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_COMPILE_WARNING_AS_ERROR_BACKUP ${CMAKE_COMPILE_WARNING_AS_ERROR})
set(CMAKE_COMPILE_WARNING_AS_ERROR OFF)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/vendor/moonlight-common-c)
set(CMAKE_COMPILE_WARNING_AS_ERROR ${CMAKE_COMPILE_WARNING_AS_ERROR_BACKUP})
set(CMAKE_POSITION_INDEPENDENT_CODE ${CMAKE_POSITION_INDEPENDENT_CODE_BACKUP})
unset(CMAKE_POSITION_INDEPENDENT_CODE_BACKUP)

# === Static linking: vcpkg x64-windows-static ===
# Override with: cmake --preset windows-x64 -DSTATIC_VCPKG=<path>
set(STATIC_VCPKG "C:/vcpkg/installed/x64-windows-static" CACHE PATH
    "Path to the vcpkg x64-windows-static installed tree")
set(STATIC_LIB_DIR "${STATIC_VCPKG}/lib")
set(STATIC_INC_DIR "${STATIC_VCPKG}/include")

# Use /MT (static CRT) — no vcruntime140.dll dependency
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

find_package(libobs REQUIRED)

add_library(${CMAKE_PROJECT_NAME} MODULE)

# Static CRT + override output name
set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
    COMPILE_WARNING_AS_ERROR OFF
    OUTPUT_NAME "RizipMoonlightStream"
)

# OBS plugin API (dynamic — always present in OBS)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
    OBS::libobs
    moonlight-common-c
    enet
)

# Static OpenSSL (no libcrypto-3-x64.dll / libssl-3-x64.dll)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
    ${STATIC_LIB_DIR}/libssl.lib
    ${STATIC_LIB_DIR}/libcrypto.lib
    ws2_32
    winmm
    dnsapi
    crypt32
    bcrypt
    iphlpapi
    secur32
    ${STATIC_LIB_DIR}/zs.lib
)

# Static libcurl (no libcurl.dll)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${STATIC_LIB_DIR}/libcurl.lib)

# Static expat (no libexpat.dll)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${STATIC_LIB_DIR}/libexpatMT.lib)

# Static opus (no opus.dll)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${STATIC_LIB_DIR}/opus.lib)

# FFmpeg via OBS deps — DELAYLOAD so plugin loads even if DLLs missing
target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.deps/obs-deps-2025-07-11-x64/lib
)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE avcodec avutil)

if(MSVC)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE
        /wd4996
        /DELAYLOAD:avcodec-61.dll
        /DELAYLOAD:avutil-59.dll
        /DELAYLOAD:w32-pthreads.dll
    )
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE _ENABLE_CSTD_ATOMICS CURL_STATICLIB USE_OPENSSL)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE delayimp)
endif()

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/moonlight-common-c/nanors
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/moonlight-common-c/nanors/deps
    ${CMAKE_CURRENT_SOURCE_DIR}/.deps/obs-deps-2025-07-11-x64/include
    ${STATIC_INC_DIR}
)

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    src/plugin-main.c
    src/moonlight-source.c
    src/host_store.c
    src/nvhttp-adapter.c
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
# Override output DLL name
set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME "RizipMoonlightStream")

# Disable treat-warnings-as-errors
set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES COMPILE_WARNING_AS_ERROR OFF)

# Static CRT for all bundled static libs
set_target_properties(moonlight-common-c PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
set_target_properties(enet PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
if(TARGET plugin-support)
    set_target_properties(plugin-support PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# Only bundle locale — no DLLs needed (everything static or delay-loaded)
add_custom_command(TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:${CMAKE_PROJECT_NAME}>/data/locale"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/data/locale/en-US.ini"
        "$<TARGET_FILE_DIR:${CMAKE_PROJECT_NAME}>/data/locale/en-US.ini"
    COMMENT "Bundling locale"
)
