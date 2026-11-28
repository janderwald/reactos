
# The MSM notifications are Vista ones
add_definitions(-D_WIN32_WINNT=0x600)

include_directories(
    ${REACTOS_SOURCE_DIR}/sdk/include/reactos/idl
    ${REACTOS_SOURCE_DIR}/sdk/include/reactos/drivers/ndisuio)
add_rpc_files(server ${REACTOS_SOURCE_DIR}/sdk/include/reactos/idl/wlansvc.idl)

# Includes the wpa_supplicant headers, not precomp.h
list(APPEND PCH_SKIP_SOURCE
    supplicant.c)

list(APPEND SOURCE
    wlansvc.c
    ndis.c
    notify.c
    profile.c
    rpcserver.c
    store.c
    precomp.h
    ${PCH_SKIP_SOURCE}
    ${CMAKE_CURRENT_BINARY_DIR}/wlansvc_s.c)

# wpa_supplicant headers, warnings which are harmless there would stop the build
if(MSVC)
    set_source_files_properties(supplicant.c PROPERTIES COMPILE_OPTIONS "/wd4267;/wd4996;/wd4090")
endif()

add_executable(wlansvc ${SOURCE} wlansvc.rc)

if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
    target_compile_options(wlansvc PRIVATE "-Wno-cast-calling-convention")
endif()

target_link_libraries(wlansvc wpasupp)

if(NOT MSVC)
    target_link_libraries(wlansvc ${PSEH_LIB})
endif()

set_module_type(wlansvc win32cui UNICODE)
add_importlibs(wlansvc advapi32 crypt32 rpcrt4 iphlpapi ws2_32 msvcrt kernel32 ntdll)
add_pch(wlansvc precomp.h "${PCH_SKIP_SOURCE}")
add_cd_file(TARGET wlansvc DESTINATION reactos/system32 FOR all)
