
# The MSM notifications are Vista ones
add_definitions(-D_WIN32_WINNT=0x600)

add_executable(wlantest wlantest.c)
set_module_type(wlantest win32cui UNICODE)
add_importlibs(wlantest wlanapi msvcrt kernel32)
add_cd_file(TARGET wlantest DESTINATION reactos/system32 FOR all)
