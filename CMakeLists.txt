cmake_minimum_required(VERSION 3.16)

project(qfsmount VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)

add_executable(qfsmount
    src/qfsmount.c
    src/qnx4.c
)

target_include_directories(qfsmount PRIVATE src)
target_compile_options(qfsmount PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-sign-compare
)
target_link_libraries(qfsmount PRIVATE PkgConfig::FUSE3)

install(TARGETS qfsmount RUNTIME DESTINATION bin)
