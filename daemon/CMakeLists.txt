# Upstream LevelDB disables RTTI; its Env subclasses must use the same setting.
set_source_files_properties(level_store.cpp PROPERTIES COMPILE_OPTIONS "-fno-rtti")
if(APPLE)
    set_source_files_properties(revision_http.cpp PROPERTIES COMPILE_OPTIONS "-fblocks")
    set(FORKFS_TLS_LIBS "-framework Network" "-framework Security" "-framework CoreFoundation")
endif()
if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "forkfsd currently supports macOS and Linux")
endif()
set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(LEVELDB_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_SOURCE_DIR}/third_party/leveldb ${CMAKE_BINARY_DIR}/third_party/leveldb)
set_target_properties(leveldb PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
link_libraries(forkfs_strings)

function(forkfs_object target)
    add_library(${target} OBJECT ${ARGN})
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(APPLE)
        target_compile_definitions(${target} PRIVATE _DARWIN_C_SOURCE=1)
    endif()
endfunction()
forkfs_object(forkfs_common namespace.cpp metadata_view.cpp maintenance.cpp gc.cpp
    revision_wire.cpp revision_service.cpp revision_http.cpp remote_revision_provider.cpp
    tiered_revision_service.cpp)
forkfs_object(forkfs_cli main.cpp rpc.cpp rpc_client.cpp)
forkfs_object(forkfs_metadata_tree_obj metadata_tree.cpp)
forkfs_object(forkfs_journal_obj journal.cpp)
forkfs_object(forkfs_level_obj level_store.cpp segment_store.cpp)
forkfs_object(forkfs_journal_fault_obj journal.cpp)
target_compile_definitions(forkfs_journal_fault_obj PRIVATE FORKFS_TEST_FAULTS=1)
forkfs_object(forkfs_level_fault_obj level_store.cpp segment_store.cpp)
target_compile_definitions(forkfs_level_fault_obj PRIVATE FORKFS_TEST_FAULTS=1)
forkfs_object(forkfs_compaction_obj compaction.cpp)
forkfs_object(forkfs_compaction_fault_obj compaction.cpp)
target_compile_definitions(forkfs_compaction_fault_obj PRIVATE FORKFS_TEST_FAULTS=1)
forkfs_object(forkfs_container_obj container.cpp)
forkfs_object(forkfs_container_legacy_obj container.cpp)
target_compile_definitions(forkfs_container_legacy_obj PRIVATE FORKFS_LEGACY_DEFAULT=1)
forkfs_object(forkfs_container_fault_obj container.cpp)
target_compile_definitions(forkfs_container_fault_obj PRIVATE FORKFS_TEST_FAULTS=1)
forkfs_object(forkfs_container_legacy_fault_obj container.cpp)
target_compile_definitions(forkfs_container_legacy_fault_obj PRIVATE FORKFS_TEST_FAULTS=1 FORKFS_LEGACY_DEFAULT=1)

set(FORKFS_OBJECT_TARGETS forkfs_common forkfs_cli forkfs_metadata_tree_obj forkfs_journal_obj forkfs_level_obj forkfs_journal_fault_obj forkfs_level_fault_obj forkfs_compaction_obj forkfs_compaction_fault_obj forkfs_container_obj forkfs_container_legacy_obj forkfs_container_fault_obj forkfs_container_legacy_fault_obj)
foreach(target ${FORKFS_OBJECT_TARGETS})
    target_link_libraries(${target} PRIVATE leveldb)
endforeach()

set(FORKFS_NORMAL_OBJECTS $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_cli> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
set(FORKFS_LEGACY_OBJECTS $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_cli> $<TARGET_OBJECTS:forkfs_container_legacy_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
set(FORKFS_FAULT_OBJECTS $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_cli> $<TARGET_OBJECTS:forkfs_container_fault_obj> $<TARGET_OBJECTS:forkfs_journal_fault_obj> $<TARGET_OBJECTS:forkfs_level_fault_obj> $<TARGET_OBJECTS:forkfs_compaction_fault_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
set(FORKFS_LEGACY_FAULT_OBJECTS $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_cli> $<TARGET_OBJECTS:forkfs_container_legacy_fault_obj> $<TARGET_OBJECTS:forkfs_journal_fault_obj> $<TARGET_OBJECTS:forkfs_level_fault_obj> $<TARGET_OBJECTS:forkfs_compaction_fault_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
add_executable(forkfsd_legacy_test ${FORKFS_LEGACY_OBJECTS})
target_compile_definitions(forkfsd_legacy_test PRIVATE FORKFS_LEGACY_DEFAULT=1)
add_executable(forkfsd ${FORKFS_NORMAL_OBJECTS})
target_compile_options(forkfsd PRIVATE -Wall -Wextra -Wpedantic)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME fs_contract_harness_selftest COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/scripts/tests/fs_contract.py --selftest)
set_tests_properties(fs_contract_harness_selftest PROPERTIES TIMEOUT 30)
add_test(NAME forkfsd_namespace_errors COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/namespace_errors.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test>)
set_tests_properties(forkfsd_namespace_errors PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_symlink_handles COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/symlink_handles.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_symlink_handles PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_symlink_attributes COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/symlink_attributes.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_symlink_attributes PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_times COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/times.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_times PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_restore COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/restore.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_restore PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_retention COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/retention.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_retention PROPERTIES TIMEOUT 120)

add_test(NAME forkfsd_discard_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/discard_rpc.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_discard_rpc PROPERTIES TIMEOUT 60)

add_test(NAME forkfsd_merge_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/merge_rpc.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_merge_rpc PROPERTIES TIMEOUT 60)
add_test(NAME forkfsd_xattr_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/xattr_rpc.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test>)
set_tests_properties(forkfsd_xattr_rpc PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_revision_history COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revision_history.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_legacy_test>)
set_tests_properties(forkfsd_revision_history PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_revision_diff COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revision_diff.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_revision_diff PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_unicode_paths COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unicode_paths.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_unicode_paths PROPERTIES TIMEOUT 120)
add_test(NAME forkfs_loopback_auth COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/scripts/tests/fskit_bridge.py)
set_tests_properties(forkfs_loopback_auth PROPERTIES TIMEOUT 30)
add_test(NAME forkfs_mount_lifecycle COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/scripts/tests/mount_lifecycle.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfs_mount_lifecycle PROPERTIES TIMEOUT 90)
add_test(NAME forkfsd_lifecycle COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/lifecycle.py $<TARGET_FILE:forkfsd_legacy_test>)
set_tests_properties(forkfsd_lifecycle PROPERTIES TIMEOUT 30)

if(NOT APPLE)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto SSL)
    set(FORKFS_TLS_LIBS OpenSSL::SSL)
    foreach(target ${FORKFS_OBJECT_TARGETS})
        target_link_libraries(${target} PRIVATE OpenSSL::Crypto OpenSSL::SSL)
    endforeach()
    target_link_libraries(forkfsd PRIVATE OpenSSL::Crypto OpenSSL::SSL)
endif()
# Crash hooks are compiled only into this test executable.
add_executable(forkfsd_fault_test ${FORKFS_LEGACY_FAULT_OBJECTS})
target_compile_definitions(forkfsd_fault_test PRIVATE FORKFS_TEST_FAULTS=1 FORKFS_LEGACY_DEFAULT=1)
target_compile_options(forkfsd_fault_test PRIVATE -Wall -Wextra -Wpedantic)
if(NOT APPLE)
    target_link_libraries(forkfsd_fault_test PRIVATE OpenSSL::Crypto OpenSSL::SSL)
endif()
add_test(NAME forkfsd_journal COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/journal.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_journal PROPERTIES TIMEOUT 180)
add_test(NAME forkfsd_checkpoint COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/checkpoint.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_checkpoint PROPERTIES TIMEOUT 60)
add_test(NAME forkfsd_batch COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/batch.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_batch PROPERTIES TIMEOUT 60)
find_package(Threads REQUIRED)
add_executable(forkfsd_transaction_test tests/transaction.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_legacy_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_transaction_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(forkfsd_transaction_test PRIVATE _DARWIN_C_SOURCE=1)
target_compile_options(forkfsd_transaction_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd PRIVATE Threads::Threads)
target_link_libraries(forkfsd_fault_test PRIVATE Threads::Threads)
target_link_libraries(forkfsd_transaction_test PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfsd_transaction_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_transaction_concurrency COMMAND forkfsd_transaction_test)
set_tests_properties(forkfsd_transaction_concurrency PROPERTIES TIMEOUT 60)
add_test(NAME forkfsd_namespace COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/namespace.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_namespace PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_worlds COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/worlds.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_worlds PROPERTIES TIMEOUT 120)
add_executable(forkfsd_lsm_test tests/lsm.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_legacy_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_lsm_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(forkfsd_lsm_test PRIVATE _DARWIN_C_SOURCE=1)
target_compile_options(forkfsd_lsm_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd_lsm_test PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfsd_lsm_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_lsm COMMAND forkfsd_lsm_test)
set_tests_properties(forkfsd_lsm PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_compaction COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/compaction.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_compaction PROPERTIES TIMEOUT 60)
add_executable(forkfsd_maintenance_test tests/maintenance.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_legacy_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_maintenance_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(forkfsd_maintenance_test PRIVATE _DARWIN_C_SOURCE=1)
target_compile_options(forkfsd_maintenance_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd_maintenance_test PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfsd_maintenance_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_maintenance COMMAND forkfsd_maintenance_test)
set_tests_properties(forkfsd_maintenance PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_service_compaction COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/service_compaction.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test>)
set_tests_properties(forkfsd_service_compaction PROPERTIES TIMEOUT 60)
add_executable(forkfsd_staged_compaction_test tests/staged_compaction.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_legacy_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_staged_compaction_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(forkfsd_staged_compaction_test PRIVATE _DARWIN_C_SOURCE=1)
target_compile_options(forkfsd_staged_compaction_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd_staged_compaction_test PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfsd_staged_compaction_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_staged_compaction COMMAND forkfsd_staged_compaction_test)
set_tests_properties(forkfsd_staged_compaction PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_staged_crash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/staged_crash.py $<TARGET_FILE:forkfsd_legacy_test> $<TARGET_FILE:forkfsd_fault_test> $<TARGET_FILE:forkfsd_staged_compaction_test>)
set_tests_properties(forkfsd_staged_crash PROPERTIES TIMEOUT 120)

add_executable(forkfsd_leveldb_fault_test ${FORKFS_FAULT_OBJECTS})
add_executable(forkfsd_leveldb_transaction_test tests/transaction.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
add_executable(forkfsd_handles_test tests/handles.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_handles_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_handles COMMAND forkfsd_handles_test)
set_tests_properties(forkfsd_handles PROPERTIES TIMEOUT 120)
add_executable(forkfsd_file_io_test tests/file_io.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_file_io_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_file_io COMMAND forkfsd_file_io_test)
set_tests_properties(forkfsd_file_io PROPERTIES TIMEOUT 120)
add_executable(forkfsd_chunked_test tests/chunked.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_chunked_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_chunked COMMAND forkfsd_chunked_test)
set_tests_properties(forkfsd_chunked PROPERTIES TIMEOUT 120)
add_executable(forkfsd_large_files_test tests/large_files.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_large_files_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_large_files COMMAND forkfsd_large_files_test)
set_tests_properties(forkfsd_large_files PROPERTIES TIMEOUT 120)
add_executable(forkfsd_allocation_test tests/allocation.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_allocation_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_allocation COMMAND forkfsd_allocation_test)
set_tests_properties(forkfsd_allocation PROPERTIES TIMEOUT 120)
add_executable(forkfsd_directory_fixture EXCLUDE_FROM_ALL tests/directory_fixture.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_directory_fixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(forkfsd_file_flags_test tests/file_flags.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_file_flags_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_file_flags COMMAND forkfsd_file_flags_test)
set_tests_properties(forkfsd_file_flags PROPERTIES TIMEOUT 120)
add_executable(forkfsd_seek_regions_test tests/seek_regions.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_seek_regions_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_seek_regions COMMAND forkfsd_seek_regions_test)
set_tests_properties(forkfsd_seek_regions PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_storage_errors COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/storage_errors.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_storage_errors PROPERTIES TIMEOUT 180)
add_executable(forkfsd_chunk_retirement_test tests/chunk_retirement.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
add_executable(forkfsd_chunk_retirement_fault_test tests/chunk_retirement.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_fault_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
foreach(target forkfsd_chunk_retirement_test forkfsd_chunk_retirement_fault_test)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()
add_test(NAME forkfsd_chunk_retirement COMMAND forkfsd_chunk_retirement_test)
set_tests_properties(forkfsd_chunk_retirement PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_chunk_retirement_crash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/chunk_retirement_crash.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_chunk_retirement_test> $<TARGET_FILE:forkfsd_chunk_retirement_fault_test>)
set_tests_properties(forkfsd_chunk_retirement_crash PROPERTIES TIMEOUT 180)
add_executable(forkfsd_retention_test tests/retention.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_retention_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_retention_core COMMAND forkfsd_retention_test)
set_tests_properties(forkfsd_retention_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_symlink_handles_test tests/symlink_handles.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_symlink_handles_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_symlink_handles_core COMMAND forkfsd_symlink_handles_test)
set_tests_properties(forkfsd_symlink_handles_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_directory_metadata_handles_test tests/directory_metadata_handles.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_directory_metadata_handles_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_directory_metadata_handles_core COMMAND forkfsd_directory_metadata_handles_test)
set_tests_properties(forkfsd_directory_metadata_handles_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_fifo_test tests/fifo.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
add_executable(forkfsd_socket_test tests/socket.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_fifo_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(forkfsd_socket_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_fifo_core COMMAND forkfsd_fifo_test)
set_tests_properties(forkfsd_fifo_core PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_socket_core COMMAND forkfsd_socket_test)
set_tests_properties(forkfsd_socket_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_times_test tests/times.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_times_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_times_core COMMAND forkfsd_times_test)
set_tests_properties(forkfsd_times_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_xattrs_test tests/xattrs.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_xattrs_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_xattrs COMMAND forkfsd_xattrs_test)
set_tests_properties(forkfsd_xattrs PROPERTIES TIMEOUT 120)
add_executable(forkfsd_restore_test tests/restore.cpp $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_compaction_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_restore_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_restore_core COMMAND forkfsd_restore_test)
set_tests_properties(forkfsd_restore_core PROPERTIES TIMEOUT 120)
add_executable(forkfsd_object_cache_test tests/object_cache.cpp $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj>)
target_include_directories(forkfsd_object_cache_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_object_cache COMMAND forkfsd_object_cache_test)
set_tests_properties(forkfsd_object_cache PROPERTIES TIMEOUT 60)
target_include_directories(forkfsd_leveldb_transaction_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME forkfsd_leveldb_concurrency COMMAND forkfsd_leveldb_transaction_test)
set_tests_properties(forkfsd_leveldb_concurrency PROPERTIES TIMEOUT 60)
target_compile_definitions(forkfsd_leveldb_fault_test PRIVATE FORKFS_TEST_FAULTS=1)
add_test(NAME forkfsd_leveldb COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/leveldb.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_leveldb PROPERTIES TIMEOUT 180)
foreach(target forkfsd_directory_fixture forkfsd_seek_regions_test forkfsd forkfsd_legacy_test forkfsd_fault_test forkfsd_transaction_test forkfsd_lsm_test forkfsd_maintenance_test forkfsd_staged_compaction_test forkfsd_leveldb_fault_test forkfsd_leveldb_transaction_test forkfsd_object_cache_test forkfsd_file_io_test forkfsd_chunked_test forkfsd_large_files_test forkfsd_allocation_test forkfsd_file_flags_test forkfsd_chunk_retirement_test forkfsd_chunk_retirement_fault_test forkfsd_symlink_handles_test forkfsd_directory_metadata_handles_test forkfsd_fifo_test forkfsd_socket_test forkfsd_times_test forkfsd_xattrs_test forkfsd_restore_test forkfsd_retention_test forkfsd_handles_test)
    target_link_libraries(${target} PRIVATE leveldb Threads::Threads ${FORKFS_TLS_LIBS})
    if(NOT APPLE)
        target_link_libraries(${target} PRIVATE OpenSSL::Crypto)
    endif()
endforeach()
foreach(target forkfsd_transaction_test forkfsd_lsm_test forkfsd_maintenance_test forkfsd_staged_compaction_test)
    target_compile_definitions(${target} PRIVATE FORKFS_LEGACY_DEFAULT=1)
endforeach()
add_test(NAME forkfsd_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_rpc PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_file_io_crash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/file_io_crash.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_file_io_crash PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_handles_crash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/handles_crash.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_handles_crash PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_sessions COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/sessions.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_sessions PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_session_cleanup_errors COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/session_cleanup_errors.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_session_cleanup_errors PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_symlinks COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/symlinks.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_symlinks PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_attributes COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/attributes.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_attributes PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_directories COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/directories.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_directories PROPERTIES TIMEOUT 180)
add_test(NAME forkfsd_save COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/save.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_save PROPERTIES TIMEOUT 120)

add_executable(forkfsd_inode_paths_test tests/inode_paths.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfsd_inode_paths_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(forkfsd_inode_paths_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_inode_paths COMMAND forkfsd_inode_paths_test)
set_tests_properties(forkfsd_inode_paths PROPERTIES TIMEOUT 120)

add_executable(forkfsd_trailing_paths_test tests/trailing_paths.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfsd_trailing_paths_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(forkfsd_trailing_paths_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_trailing_paths COMMAND forkfsd_trailing_paths_test)
set_tests_properties(forkfsd_trailing_paths PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_trailing_mutations_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/trailing_mutations_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_trailing_mutations_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_mkdir_trailing_test tests/mkdir_trailing.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfsd_mkdir_trailing_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(forkfsd_mkdir_trailing_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_mkdir_trailing COMMAND forkfsd_mkdir_trailing_test)
set_tests_properties(forkfsd_mkdir_trailing PROPERTIES TIMEOUT 120)

add_executable(forkfsd_metadata_tree_test tests/metadata_tree.cpp $<TARGET_OBJECTS:forkfs_metadata_tree_obj> $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj>)
target_include_directories(forkfsd_metadata_tree_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(forkfsd_metadata_tree_test PRIVATE leveldb Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfsd_metadata_tree_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_metadata_tree COMMAND forkfsd_metadata_tree_test)
set_tests_properties(forkfsd_metadata_tree PROPERTIES TIMEOUT 60)

add_test(NAME forkfsd_gc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/gc.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_gc PROPERTIES TIMEOUT 120)

# Preserve the metadata library exposed by the existing storage backend.
add_library(forkfs_metadata STATIC $<TARGET_OBJECTS:forkfs_journal_obj> $<TARGET_OBJECTS:forkfs_level_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfs_metadata PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfs_metadata PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfs_metadata PUBLIC leveldb Threads::Threads ${FORKFS_TLS_LIBS})
if(NOT APPLE)
    target_link_libraries(forkfs_metadata PUBLIC OpenSSL::Crypto)
endif()

add_test(NAME forkfs_revision_only COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revision_only.py ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR})
set_tests_properties(forkfs_revision_only PROPERTIES TIMEOUT 120)

add_test(NAME forkfsd_inode_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/inode_rpc.py $<TARGET_FILE:forkfsd> ${CMAKE_SOURCE_DIR}/scripts/fskit-config.py)
set_tests_properties(forkfsd_inode_rpc PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_fifo_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/fifo_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_fifo_rpc PROPERTIES TIMEOUT 60)
add_test(NAME forkfsd_directory_handles_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/directory_handles_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_directory_handles_rpc PROPERTIES TIMEOUT 60)
add_test(NAME forkfsd_socket_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/socket_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_socket_rpc PROPERTIES TIMEOUT 60)

# Opt-in manual Namespace API creation probe; not part of default builds/CTest.
add_executable(forkfsd_create_probe EXCLUDE_FROM_ALL tests/create_probe.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_create_probe PRIVATE forkfs_metadata)

add_executable(forkfsd_immutable_test tests/immutable.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_immutable_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_immutable COMMAND forkfsd_immutable_test)
set_tests_properties(forkfsd_immutable PROPERTIES TIMEOUT 120)

add_executable(forkfsd_link_limits_test tests/link_limits.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_link_limits_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_link_limits COMMAND forkfsd_link_limits_test)
set_tests_properties(forkfsd_link_limits PROPERTIES TIMEOUT 120)

add_executable(forkfsd_append_flags_test tests/append_flags.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_append_flags_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_append_flags COMMAND forkfsd_append_flags_test)
set_tests_properties(forkfsd_append_flags PROPERTIES TIMEOUT 120)

add_executable(forkfsd_volume_name_test tests/volume_name.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_volume_name_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_volume_name COMMAND forkfsd_volume_name_test)
set_tests_properties(forkfsd_volume_name PROPERTIES TIMEOUT 120)

add_executable(forkfsd_hole_punch_test tests/hole_punch.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_hole_punch_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_hole_punch COMMAND forkfsd_hole_punch_test)
set_tests_properties(forkfsd_hole_punch PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_hole_punch_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/hole_punch_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_hole_punch_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_exchange_test tests/exchange.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_exchange_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_exchange COMMAND forkfsd_exchange_test)
set_tests_properties(forkfsd_exchange PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_exchange_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/exchange_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_exchange_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_rename_exclusive_test tests/rename_exclusive.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_rename_exclusive_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_rename_exclusive COMMAND forkfsd_rename_exclusive_test)
set_tests_properties(forkfsd_rename_exclusive PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_rename_exclusive_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/rename_exclusive_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_rename_exclusive_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_clone_file_test tests/clone_file.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_clone_file_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_clone_file COMMAND forkfsd_clone_file_test)
set_tests_properties(forkfsd_clone_file PROPERTIES TIMEOUT 120)
add_executable(forkfsd_clone_file_scale_test tests/clone_file_scale.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_fault_obj>
    $<TARGET_OBJECTS:forkfs_journal_fault_obj> $<TARGET_OBJECTS:forkfs_level_fault_obj>
    $<TARGET_OBJECTS:forkfs_compaction_fault_obj> $<TARGET_OBJECTS:forkfs_metadata_tree_obj>)
target_include_directories(forkfsd_clone_file_scale_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(forkfsd_clone_file_scale_test PRIVATE FORKFS_TEST_FAULTS=1)
target_link_libraries(forkfsd_clone_file_scale_test PRIVATE leveldb Threads::Threads ${FORKFS_TLS_LIBS})
if(NOT APPLE)
    target_link_libraries(forkfsd_clone_file_scale_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfsd_clone_file_scale COMMAND forkfsd_clone_file_scale_test)
set_tests_properties(forkfsd_clone_file_scale PROPERTIES TIMEOUT 600)
add_test(NAME forkfsd_clone_file_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/clone_file_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_clone_file_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_online_gc_test tests/online_gc.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_online_gc_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_online_gc COMMAND forkfsd_online_gc_test)
set_tests_properties(forkfsd_online_gc PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_online_gc_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/online_gc_rpc.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_online_gc_rpc PROPERTIES TIMEOUT 120)

add_executable(forkfsd_content_segments_test tests/content_segments.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_link_libraries(forkfsd_content_segments_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_content_segments COMMAND forkfsd_content_segments_test)
set_tests_properties(forkfsd_content_segments PROPERTIES TIMEOUT 120)
add_test(NAME forkfsd_content_segments_crash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/content_segments_crash.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfsd_leveldb_fault_test>)
set_tests_properties(forkfsd_content_segments_crash PROPERTIES TIMEOUT 120)

add_executable(forkfsd_revision_service_test tests/revision_service_test.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfsd_revision_service_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfsd_revision_service_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd_revision_service_test PRIVATE forkfs_metadata)
add_test(NAME forkfsd_revision_service COMMAND forkfsd_revision_service_test)
set_tests_properties(forkfsd_revision_service PROPERTIES TIMEOUT 120)

add_test(NAME forkfsd_revision_sync_e2e COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revision_service_e2e.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_revision_sync_e2e PROPERTIES TIMEOUT 120)

add_library(forkfs_revsvc_obj OBJECT revsvc/auth.cpp revsvc/backend.cpp revsvc/store.cpp revsvc/server.cpp revision_wire.cpp)
target_include_directories(forkfs_revsvc_obj PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfs_revsvc_obj PRIVATE -Wall -Wextra -Wpedantic)
if(APPLE)
    target_compile_definitions(forkfs_revsvc_obj PRIVATE _DARWIN_C_SOURCE=1)
else()
    target_link_libraries(forkfs_revsvc_obj PRIVATE OpenSSL::Crypto)
endif()

add_executable(forkfs-revsvc revsvc/main.cpp $<TARGET_OBJECTS:forkfs_revsvc_obj>)
target_include_directories(forkfs-revsvc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfs-revsvc PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfs-revsvc PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfs-revsvc PRIVATE OpenSSL::Crypto)
endif()

add_executable(forkfs_revsvc_test tests/revsvc_test.cpp
    revsvc/auth.cpp revsvc/backend.cpp revsvc/store.cpp revsvc/server.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfs_revsvc_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfs_revsvc_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfs_revsvc_test PRIVATE forkfs_metadata Threads::Threads)
if(NOT APPLE)
    target_link_libraries(forkfs_revsvc_test PRIVATE OpenSSL::Crypto)
endif()
add_test(NAME forkfs_revsvc_unit COMMAND forkfs_revsvc_test)
set_tests_properties(forkfs_revsvc_unit PROPERTIES TIMEOUT 120)

add_test(NAME forkfs_revsvc_e2e COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revsvc_e2e.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfs-revsvc>)
set_tests_properties(forkfs_revsvc_e2e PROPERTIES TIMEOUT 120)

add_test(NAME forkfs_revsvc_storage_remount_e2e COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/revsvc_storage_remount_e2e.py $<TARGET_FILE:forkfsd> $<TARGET_FILE:forkfs-revsvc>)
set_tests_properties(forkfs_revsvc_storage_remount_e2e PROPERTIES TIMEOUT 120)

add_executable(forkfsd_tiered_revision_test tests/tiered_revision_test.cpp
    $<TARGET_OBJECTS:forkfs_common> $<TARGET_OBJECTS:forkfs_container_obj>
    $<TARGET_OBJECTS:forkfs_compaction_obj>)
target_include_directories(forkfsd_tiered_revision_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(forkfsd_tiered_revision_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(forkfsd_tiered_revision_test PRIVATE forkfs_metadata Threads::Threads)
add_test(NAME forkfsd_tiered_revision COMMAND forkfsd_tiered_revision_test)
set_tests_properties(forkfsd_tiered_revision PROPERTIES TIMEOUT 120)

add_test(NAME forkfsd_tiered_mount_e2e COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/tiered_mount_e2e.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_tiered_mount_e2e PROPERTIES TIMEOUT 120)

add_test(NAME forkfsd_buffered_durability COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/buffered_durability.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_buffered_durability PROPERTIES TIMEOUT 60)

add_test(NAME forkfsd_keepalive_and_compound_rpc COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/keepalive_and_compound_rpc.py $<TARGET_FILE:forkfsd>)
set_tests_properties(forkfsd_keepalive_and_compound_rpc PROPERTIES TIMEOUT 60)

if(APPLE)
    # Use host APFS scratch independently of the build filesystem; no FSKit mount needed.
    add_test(NAME forkfs_copy_transfer_reference COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/scripts/tests/copy_transfer_mount.py /private/tmp --reference-apfs)
    set_tests_properties(forkfs_copy_transfer_reference PROPERTIES TIMEOUT 120)
    add_test(NAME forkfs_volume_capacity_reference COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/scripts/tests/volume_capacity_mount.py /private/tmp --reference-apfs)
    set_tests_properties(forkfs_volume_capacity_reference PROPERTIES TIMEOUT 60)
    add_test(NAME forkfs_sync_reference COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/scripts/tests/sync_mount.py /private/tmp --reference-apfs)
    set_tests_properties(forkfs_sync_reference PROPERTIES TIMEOUT 90)
    add_test(NAME forkfs_git_linked_worktree_reference COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/scripts/tests/filesystem_compat.py /private/tmp --reference-apfs --case git-linked-worktree)
    set_tests_properties(forkfs_git_linked_worktree_reference PROPERTIES TIMEOUT 150)
endif()
