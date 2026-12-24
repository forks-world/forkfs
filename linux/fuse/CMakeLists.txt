find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_executable(forkfs-fuse
    main.cpp
    ${CMAKE_SOURCE_DIR}/daemon/rpc_client.cpp
)
target_include_directories(forkfs-fuse PRIVATE ${CMAKE_SOURCE_DIR}/daemon)
target_compile_options(forkfs-fuse PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfs-fuse PRIVATE forkfs_strings PkgConfig::FUSE3 Threads::Threads)

add_test(NAME forkfs_linux_fuse_mount
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuse_mount_test.py
        $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfs-fuse>
        ${CMAKE_SOURCE_DIR}/scripts/mount-forkfs-linux.py)
set_tests_properties(forkfs_linux_fuse_mount PROPERTIES TIMEOUT 120)
