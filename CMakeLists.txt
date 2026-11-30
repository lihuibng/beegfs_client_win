cmake_minimum_required(VERSION 3.25)

project(beegfs_win LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BEEGFS_BUILD_TESTS "Build unit tests" ON)

add_library(beegfs_common STATIC
    src/common/error.cpp
    src/common/identity_map.cpp
)
target_include_directories(beegfs_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(beegfs_common PUBLIC cxx_std_20)

add_library(beegfs_protocol STATIC
    src/protocol/byte_io.cpp
    src/protocol/messages.cpp
)
target_include_directories(beegfs_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(beegfs_protocol PUBLIC cxx_std_20)
target_link_libraries(beegfs_protocol PUBLIC beegfs_common bcrypt)

add_library(beegfs_transport STATIC
    src/transport/tcp_connection.cpp
    src/transport/udp.cpp
)
target_link_libraries(beegfs_transport PUBLIC beegfs_protocol)
if (WIN32)
    target_link_libraries(beegfs_transport PUBLIC ws2_32)
endif()
target_compile_definitions(beegfs_transport PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

add_library(beegfs_storage STATIC
    src/storage/stripe.cpp
)
target_link_libraries(beegfs_storage PUBLIC beegfs_protocol)

add_library(beegfs_client STATIC
    src/client/client.cpp
)
target_link_libraries(beegfs_client PUBLIC beegfs_transport beegfs_storage)
if (MSVC)
    target_compile_options(beegfs_client PRIVATE /W4 /permissive- /utf-8)
endif()

add_library(beegfs_filesystem STATIC
    src/filesystem/filesystem.cpp
    src/filesystem/error_mapping.cpp
)
target_link_libraries(beegfs_filesystem PUBLIC beegfs_client)
if (MSVC)
    target_compile_options(beegfs_filesystem PRIVATE /W4 /permissive- /utf-8)
endif()

if (MSVC)
    target_compile_options(beegfs_common PRIVATE /W4 /permissive- /utf-8)
    target_compile_options(beegfs_protocol PRIVATE /W4 /permissive- /utf-8)
    target_compile_options(beegfs_transport PRIVATE /W4 /permissive- /utf-8)
endif()

option(BEEGFS_BUILD_WINFSP "Build the WinFsp adapter and mount host" ON)
if (BEEGFS_BUILD_WINFSP)
    set(BEEGFS_WINFSP_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/3rd/winfsp/inc" CACHE PATH
        "WinFsp include directory (contains winfsp/winfsp.h)")
    set(BEEGFS_WINFSP_ROOT "" CACHE PATH
        "WinFsp install root, containing inc/ and lib/ or bin/")
    find_library(BEEGFS_WINFSP_LIBRARY NAMES winfsp-x64
        PATHS
            "${BEEGFS_WINFSP_ROOT}/lib"
            "${BEEGFS_WINFSP_ROOT}/bin"
            "${CMAKE_CURRENT_SOURCE_DIR}/build/winfsp-src/build/VStudio/build/Release"
            "${CMAKE_CURRENT_SOURCE_DIR}/build/winfsp-src/opt/fsext/lib"
        NO_DEFAULT_PATH
    )
    if (BEEGFS_WINFSP_LIBRARY)
        add_library(beegfs_winfsp STATIC src/winfsp/adapter.cpp)
        target_include_directories(beegfs_winfsp PUBLIC ${BEEGFS_WINFSP_INCLUDE})
        target_compile_definitions(beegfs_winfsp PRIVATE
            WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
        target_link_libraries(beegfs_winfsp PUBLIC
            beegfs_filesystem ${BEEGFS_WINFSP_LIBRARY} advapi32)
        if (MSVC)
            target_compile_options(beegfs_winfsp PRIVATE /W4 /permissive- /utf-8)
        endif()

        add_executable(beegfs_mount tools/beegfs_mount/main.cpp)
        target_link_libraries(beegfs_mount PRIVATE beegfs_winfsp)
        if (MSVC)
            target_compile_options(beegfs_mount PRIVATE /W4 /permissive- /utf-8)
        endif()
        if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/winfsp/winfsp-x64.dll")
            add_custom_command(TARGET beegfs_mount POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/winfsp/winfsp-x64.dll"
                    "$<TARGET_FILE_DIR:beegfs_mount>"
                VERBATIM
            )
        endif()
    else()
        message(STATUS "WinFsp import library not found; adapter/mount host skipped")
    endif()
endif()

if (BEEGFS_BUILD_TESTS)
    enable_testing()

    include(FetchContent)
    if (BEEGFS_GTEST_USE_FIND_PACKAGE)
        find_package(GTest CONFIG REQUIRED)
    else()
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.18.0
            GIT_SHALLOW TRUE
            EXCLUDE_FROM_ALL
        )
        FetchContent_MakeAvailable(googletest)
    endif()
    include(GoogleTest)

    function(beegfs_add_unit_test target prefix)
        add_executable(${target} ${ARGN})
        target_link_libraries(${target} PRIVATE GTest::gtest_main)
        if (MSVC)
            target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        endif()
        target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit)
        gtest_discover_tests(${target}
            TEST_PREFIX "${prefix}."
            PROPERTIES LABELS "unit"
            DISCOVERY_TIMEOUT 30
        )
    endfunction()

    beegfs_add_unit_test(unit_common_tests error tests/unit/error_tests.cpp tests/unit/identity_map_tests.cpp tests/unit/coherence_tests.cpp tests/unit/mount_config_tests.cpp)
    target_link_libraries(unit_common_tests PRIVATE beegfs_common)

    beegfs_add_unit_test(unit_protocol_tests protocol
        tests/unit/byte_io_tests.cpp
        tests/unit/header_tests.cpp
        tests/unit/messages_discovery_tests.cpp
        tests/unit/messages_metadata_tests.cpp
        tests/unit/messages_mutation_tests.cpp
        tests/unit/messages_storage_tests.cpp
        tests/unit/messages_xattr_tests.cpp
        tests/unit/messages_invalidation_tests.cpp
        tests/unit/messages_mgmt_tests.cpp
        tests/unit/truncation_fuzz_tests.cpp
    )
    target_link_libraries(unit_protocol_tests PRIVATE beegfs_protocol beegfs_storage)

    beegfs_add_unit_test(unit_storage_tests storage tests/unit/stripe_tests.cpp)
    target_link_libraries(unit_storage_tests PRIVATE beegfs_storage)

    beegfs_add_unit_test(unit_transport_tests transport tests/unit/transport_loopback_tests.cpp)
    target_link_libraries(unit_transport_tests PRIVATE beegfs_transport)
    target_compile_definitions(unit_transport_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
    )

    beegfs_add_unit_test(unit_client_tests client tests/unit/client_tests.cpp)
    target_link_libraries(unit_client_tests PRIVATE beegfs_client beegfs_filesystem)

    beegfs_add_unit_test(unit_filesystem_tests filesystem tests/unit/filesystem_tests.cpp)
    target_link_libraries(unit_filesystem_tests PRIVATE beegfs_filesystem)

    add_executable(live_discovery tests/integration/live_discovery.cpp)
    target_link_libraries(live_discovery PRIVATE beegfs_transport)
    if (MSVC)
        target_compile_options(live_discovery PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_read tests/integration/live_read.cpp)
    target_link_libraries(live_read PRIVATE beegfs_client)
    if (MSVC)
        target_compile_options(live_read PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_mutation tests/integration/live_mutation.cpp)
    target_link_libraries(live_mutation PRIVATE beegfs_client)
    if (MSVC)
        target_compile_options(live_mutation PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_stat tests/integration/live_stat.cpp)
    target_link_libraries(live_stat PRIVATE beegfs_client)
    if (MSVC)
        target_compile_options(live_stat PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_enumeration tests/integration/live_enumeration.cpp)
    target_link_libraries(live_enumeration PRIVATE beegfs_client)
    if (MSVC)
        target_compile_options(live_enumeration PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_write tests/integration/live_write.cpp)
    target_link_libraries(live_write PRIVATE beegfs_client)
    if (MSVC)
        target_compile_options(live_write PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(live_lost_session_flush tests/integration/live_lost_session_flush.cpp)
    target_link_libraries(live_lost_session_flush PRIVATE beegfs_client)
    target_compile_definitions(live_lost_session_flush PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if (MSVC)
        target_compile_options(live_lost_session_flush PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(reparse_test tests/integration/reparse_test.cpp)

    add_executable(delete_pending_test tests/integration/delete_pending_test.cpp)
    add_executable(share_policy_test tests/integration/share_policy_test.cpp)

    add_executable(ea_test tests/integration/ea_test.cpp)
    target_link_libraries(ea_test PRIVATE)
    target_compile_definitions(ea_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(live_overwrite tests/integration/live_overwrite.cpp)
    target_link_libraries(live_overwrite PRIVATE beegfs_filesystem)

    add_executable(live_lock_stale tests/integration/live_lock_stale.cpp)
    target_link_libraries(live_lock_stale PRIVATE beegfs_filesystem)

    add_executable(live_locks tests/integration/live_locks.cpp)
    target_link_libraries(live_locks PRIVATE beegfs_filesystem)

    add_executable(live_range_lock tests/integration/live_range_lock.cpp)
    target_link_libraries(live_range_lock PRIVATE beegfs_client)

    add_executable(live_churn tests/integration/live_churn.cpp)
    target_link_libraries(live_churn PRIVATE beegfs_client)

    add_executable(live_clean_clients tests/integration/live_clean_clients.cpp)
    target_link_libraries(live_clean_clients PRIVATE beegfs_transport)

    add_executable(live_targets tests/integration/live_targets.cpp)
    target_link_libraries(live_targets PRIVATE beegfs_transport)

    add_executable(live_statfs tests/integration/live_statfs.cpp)
    target_link_libraries(live_statfs PRIVATE beegfs_client)

    add_executable(live_mgmt tests/integration/live_mgmt.cpp)
    target_link_libraries(live_mgmt PRIVATE beegfs_client)

    add_executable(live_mtime_probe tests/integration/live_mtime_probe.cpp)
    target_link_libraries(live_mtime_probe PRIVATE beegfs_client)

    add_executable(live_sparse tests/integration/live_sparse.cpp)
    target_link_libraries(live_sparse PRIVATE beegfs_client)

    add_executable(live_twoclient tests/integration/live_twoclient.cpp)
    target_link_libraries(live_twoclient PRIVATE beegfs_filesystem)

    add_executable(live_rm tests/integration/live_rm.cpp)
    target_link_libraries(live_rm PRIVATE beegfs_filesystem)

    add_executable(live_unlink_open tests/integration/live_unlink_open.cpp)
    target_link_libraries(live_unlink_open PRIVATE beegfs_client)

    add_executable(live_xattr tests/integration/live_xattr.cpp)
    target_link_libraries(live_xattr PRIVATE beegfs_client)

    add_executable(live_symlink tests/integration/live_symlink.cpp)
    target_link_libraries(live_symlink PRIVATE beegfs_filesystem)

    add_executable(live_invalidation tests/integration/live_invalidation.cpp)
    target_link_libraries(live_invalidation PRIVATE beegfs_filesystem)

    add_executable(integrity_test tests/integration/integrity_test.cpp)
    target_link_libraries(integrity_test PRIVATE beegfs_client)

    add_executable(stress_hold tests/integration/stress_hold.cpp)
    target_link_libraries(stress_hold PRIVATE beegfs_client)
    target_compile_definitions(stress_hold PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(stress_fs tests/integration/stress_fs.cpp)
    target_link_libraries(stress_fs PRIVATE beegfs_filesystem)
    target_compile_definitions(stress_fs PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(stress tests/integration/stress.cpp)
    target_link_libraries(stress PRIVATE beegfs_client)
    target_compile_definitions(stress PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if (MSVC)
        target_compile_options(stress PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(bench tests/integration/bench.cpp)
    target_link_libraries(bench PRIVATE beegfs_client)
    target_compile_definitions(bench PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if (MSVC)
        target_compile_options(bench PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(handle_invalidation_test tests/integration/handle_invalidation_test.cpp)
    target_link_libraries(handle_invalidation_test PRIVATE beegfs_client)
    target_compile_definitions(handle_invalidation_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(acl_invalidation_test tests/integration/acl_invalidation_test.cpp)
    target_link_libraries(acl_invalidation_test PRIVATE beegfs_client advapi32)
    target_compile_definitions(acl_invalidation_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(user_permission_test tests/integration/user_permission_test.cpp)
    target_compile_definitions(user_permission_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_link_libraries(user_permission_test PRIVATE advapi32)

    add_executable(mmap_cross_client_test tests/integration/mmap_cross_client_test.cpp)
    target_link_libraries(mmap_cross_client_test PRIVATE beegfs_client)
    target_compile_definitions(mmap_cross_client_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(mmap_dirty_conflict_test tests/integration/mmap_dirty_conflict_test.cpp)
    target_link_libraries(mmap_dirty_conflict_test PRIVATE beegfs_client)
    target_compile_definitions(mmap_dirty_conflict_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(append_race_test tests/integration/append_race_test.cpp)
    target_compile_definitions(append_race_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(async_flush_test tests/integration/async_flush_test.cpp)
    target_compile_definitions(async_flush_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

    add_executable(mmap_test tests/integration/mmap_test.cpp)
    target_link_libraries(mmap_test PRIVATE beegfs_client)
    target_compile_definitions(mmap_test PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if (MSVC)
        target_compile_options(mmap_test PRIVATE /W4 /permissive- /utf-8)
    endif()

    # Windows filesystem semantics comparison harness (docs/COMPATIBILITY.md).
    add_executable(fs_semantics tests/semantics/fs_semantics.cpp)
    target_link_libraries(fs_semantics PRIVATE advapi32)
    target_compile_definitions(fs_semantics PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if (MSVC)
        target_compile_options(fs_semantics PRIVATE /W4 /permissive- /utf-8)
    endif()
endif()
