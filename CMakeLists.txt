cmake_minimum_required(VERSION 3.16)
project(filededup LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
find_package(Threads REQUIRED)
find_package(OpenSSL QUIET)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LMDB QUIET lmdb)
endif()
if(NOT LMDB_FOUND)
    find_path(LMDB_INCLUDE_DIR NAMES lmdb.h)
    find_library(LMDB_LIBRARY NAMES lmdb)
    if(LMDB_INCLUDE_DIR AND LMDB_LIBRARY)
        set(LMDB_FOUND TRUE)
        set(LMDB_INCLUDE_DIRS ${LMDB_INCLUDE_DIR})
        set(LMDB_LIBRARIES ${LMDB_LIBRARY})
    endif()
endif()

add_library(filededup_hashing STATIC
    core/hashing.cpp
)
target_include_directories(filededup_hashing PUBLIC
    ${CMAKE_SOURCE_DIR}/core
)
target_link_libraries(filededup_hashing PUBLIC Threads::Threads)
if(OpenSSL_FOUND)
    target_link_libraries(filededup_hashing PRIVATE OpenSSL::Crypto)
    target_compile_definitions(filededup_hashing PRIVATE FILEDEDUP_HAVE_OPENSSL=1)
endif()

add_library(filededup_foundation STATIC
    core/logger.cpp
    core/config.cpp
    core/json_interface.cpp
)
target_include_directories(filededup_foundation PUBLIC
    ${CMAKE_SOURCE_DIR}/core
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(filededup_foundation PUBLIC
    filededup_hashing
    Threads::Threads
)

add_executable(filededup tools/scanner.cpp)
target_link_libraries(filededup PRIVATE filededup_foundation filededup_hashing)

if(LMDB_FOUND)
    add_library(catalog_store STATIC
        core/catalog_store.cpp
    )
    target_include_directories(catalog_store PUBLIC
        ${CMAKE_SOURCE_DIR}/core
        ${LMDB_INCLUDE_DIRS}
    )
    target_link_libraries(catalog_store PUBLIC
        filededup_hashing
        ${LMDB_LIBRARIES}
    )
    target_link_libraries(filededup PRIVATE catalog_store)
    target_compile_definitions(filededup PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)
    set(HAVE_CATALOG_STORE TRUE)
else()
    message(STATUS "LMDB not found; install liblmdb-dev to build catalog_store")
    set(HAVE_CATALOG_STORE FALSE)
endif()

add_library(duplicate_detector_core STATIC
    core/media_similarity.cpp
    core/duplicate_detector_engine.cpp
)
target_include_directories(duplicate_detector_core PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/core
)
target_link_libraries(duplicate_detector_core PUBLIC
    filededup_hashing
    Threads::Threads
)
if(HAVE_CATALOG_STORE)
    target_link_libraries(duplicate_detector_core PUBLIC catalog_store)
    target_compile_definitions(duplicate_detector_core PUBLIC FILEDEDUP_HAVE_CATALOG_STORE=1)
endif()

add_executable(duplicate_detector tools/duplicate_detector.cpp)
target_link_libraries(duplicate_detector PRIVATE duplicate_detector_core)

add_executable(duplicate_evaluator tools/duplicate_evaluator.cpp)
target_include_directories(duplicate_evaluator PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(file_organizer tools/file_organizer.cpp)
target_include_directories(file_organizer PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(file_renamer tools/file_renamer.cpp)
target_include_directories(file_renamer PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(reporter tools/reporter.cpp)
target_include_directories(reporter PRIVATE ${CMAKE_SOURCE_DIR}/include)

add_executable(metadata_extractor tools/metadata_extractor.cpp)
target_link_libraries(metadata_extractor PRIVATE filededup_foundation filededup_hashing)
if(HAVE_CATALOG_STORE)
    target_link_libraries(metadata_extractor PRIVATE catalog_store)
    target_compile_definitions(metadata_extractor PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)

    add_executable(json_to_db tools/json_to_db.cpp)
    target_link_libraries(json_to_db PRIVATE catalog_store filededup_foundation)
endif()
set(HAVE_METADATA_EXTRACTOR TRUE)

if(BUILD_TESTING)
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(filededup_tests tests/filededup_tests.cpp)
    target_link_libraries(filededup_tests PRIVATE filededup_foundation GTest::gtest_main)
    target_compile_definitions(filededup_tests PRIVATE
        FILEDEDUP_EXECUTABLE="$<TARGET_FILE:filededup>"
        FILEDEDUP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    if(HAVE_METADATA_EXTRACTOR)
        target_compile_definitions(filededup_tests PRIVATE
            METADATA_EXTRACTOR_EXECUTABLE="$<TARGET_FILE:metadata_extractor>"
        )
        add_dependencies(filededup_tests metadata_extractor)
    endif()

    add_executable(test_duplicates tests/test_duplicates.cpp)
    target_link_libraries(test_duplicates PRIVATE duplicate_detector_core GTest::gtest_main)
    target_compile_definitions(test_duplicates PRIVATE
        DUPLICATE_DETECTOR_EXECUTABLE="$<TARGET_FILE:duplicate_detector>"
    )
    add_dependencies(test_duplicates duplicate_detector)

    include(GoogleTest)
    gtest_discover_tests(filededup_tests)
    gtest_discover_tests(test_duplicates)

    if(HAVE_CATALOG_STORE)
        target_link_libraries(filededup_tests PRIVATE catalog_store)
        target_compile_definitions(filededup_tests PRIVATE
            FILEDEDUP_HAVE_CATALOG_STORE=1
            JSON_TO_DB_EXECUTABLE="$<TARGET_FILE:json_to_db>"
        )
        add_dependencies(filededup_tests json_to_db)
        add_executable(test_catalog_store tests/test_catalog_store.cpp)
        target_link_libraries(test_catalog_store PRIVATE catalog_store GTest::gtest_main)
        gtest_discover_tests(test_catalog_store)
    endif()
endif()
