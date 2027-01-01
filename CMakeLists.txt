cmake_minimum_required(VERSION 3.16)
project(filededup LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Default to an optimized build when the user does not specify a build type
# (single-config generators such as Makefiles or Ninja). Multi-config
# generators (Visual Studio, Xcode) are unaffected: they pick a config at
# build time, and CMAKE_BUILD_TYPE stays empty for them.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type (Debug, Release, RelWithDebInfo, MinSizeRel)" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
    message(STATUS "CMAKE_BUILD_TYPE not set, defaulting to Release")
endif()

include(CTest)
include(GNUInstallDirs)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter QUIET)
find_package(OpenSSL QUIET)
find_package(PkgConfig QUIET)
# JSON parsing/serialization is handled by the external nlohmann/json library.
# The user must install it first (e.g. `sudo apt install nlohmann-json3-dev`);
# see README.md "Prerequisites & Setup" and the plan §14.1.
find_package(nlohmann_json 3.11.3 REQUIRED)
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

# Regenerate README.txt from the authoritative README.md on every build
# (make / cmake --build) whenever the input changes. Pandoc is preferred
# when installed on the host; otherwise fall back to the in-tree
# misc/markdown_to_text.py converter (kept in the repo either way).
find_program(PANDOC_EXECUTABLE NAMES pandoc)
if(PANDOC_EXECUTABLE)
    add_custom_command(
        OUTPUT ${CMAKE_SOURCE_DIR}/README.txt
        COMMAND ${PANDOC_EXECUTABLE}
            --from=markdown
            --to=ansi
            --reference-links
            --wrap=auto
            --columns=80
            --output=${CMAKE_SOURCE_DIR}/README.txt
            ${CMAKE_SOURCE_DIR}/README.md
        COMMAND sed -i
            -e [=[s/\x1b\][^\x07\x1b]*\(\x07\|\x1b\\\)//g]=]
            -e [=[s/\x1b\[[0-9;]*[A-Za-z]//g]=]
            -e "s/[[:space:]]*$//"
            ${CMAKE_SOURCE_DIR}/README.txt
        DEPENDS ${CMAKE_SOURCE_DIR}/README.md
        COMMENT "Generating README.txt from README.md (pandoc)"
        VERBATIM
    )
    add_custom_target(generate_readme_txt ALL
        DEPENDS ${CMAKE_SOURCE_DIR}/README.txt
    )
elseif(Python3_Interpreter_FOUND)
    add_custom_command(
        OUTPUT ${CMAKE_SOURCE_DIR}/README.txt
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/misc/markdown_to_text.py
            ${CMAKE_SOURCE_DIR}/README.md
            ${CMAKE_SOURCE_DIR}/README.txt
        DEPENDS ${CMAKE_SOURCE_DIR}/README.md
                ${CMAKE_SOURCE_DIR}/misc/markdown_to_text.py
        COMMENT "Generating README.txt from README.md (misc/markdown_to_text.py)"
        VERBATIM
    )
    add_custom_target(generate_readme_txt ALL
        DEPENDS ${CMAKE_SOURCE_DIR}/README.txt
    )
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
    core/progress_writer.cpp
    core/filename_date.cpp
    core/geo_timezone.cpp
)
target_include_directories(filededup_foundation PUBLIC
    ${CMAKE_SOURCE_DIR}/core
)
target_link_libraries(filededup_foundation PUBLIC
    filededup_hashing
    Threads::Threads
    nlohmann_json::nlohmann_json
)

# Path from the executable directory (bindir) to the installed config
# directory, used at runtime so `cmake --install <dir> --prefix <prefix>`
# installs are found even though the prefix can differ from the
# configure-time CMAKE_INSTALL_PREFIX baked into FILEDEDUP_DEFAULT_SYSCONFDIR.
file(RELATIVE_PATH FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR
    "${CMAKE_INSTALL_FULL_BINDIR}"
    "${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"
)
file(RELATIVE_PATH FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR
    "${CMAKE_INSTALL_FULL_BINDIR}"
    "${CMAKE_INSTALL_FULL_DATADIR}/filededup"
)

# Optional offline timezone boundary dataset for geolocation-based
# timezone resolution (see misc/generate_tz_boundaries.py). When unset or
# missing, resolution degrades gracefully to "unknown".
set(FILEDEDUP_TZDATA_FILE "" CACHE FILEPATH
    "Pre-generated tzdata.txt boundary dataset to install (optional)")

add_executable(filededup tools/scanner.cpp)
target_compile_definitions(filededup PRIVATE
    FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"
    FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR="${FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR}"
)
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
    target_link_libraries(catalog_store PRIVATE filededup_foundation)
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
    ${CMAKE_SOURCE_DIR}/core
)
target_link_libraries(duplicate_detector_core PUBLIC
    filededup_hashing
    Threads::Threads
    nlohmann_json::nlohmann_json
)
if(HAVE_CATALOG_STORE)
    target_link_libraries(duplicate_detector_core PUBLIC catalog_store)
    target_compile_definitions(duplicate_detector_core PUBLIC FILEDEDUP_HAVE_CATALOG_STORE=1)
endif()

add_executable(duplicate_detector tools/duplicate_detector.cpp)
target_link_libraries(duplicate_detector PRIVATE duplicate_detector_core filededup_foundation)

add_executable(duplicate_evaluator tools/duplicate_evaluator.cpp)
target_link_libraries(duplicate_evaluator PRIVATE filededup_foundation)
target_compile_definitions(duplicate_evaluator PRIVATE
    FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"
    FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR="${FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR}"
)
add_executable(file_organizer tools/file_organizer.cpp)
target_link_libraries(file_organizer PRIVATE filededup_foundation)
add_executable(file_renamer tools/file_renamer.cpp)
target_link_libraries(file_renamer PRIVATE filededup_foundation filededup_hashing)
target_compile_definitions(file_renamer PRIVATE
    FILEDEDUP_DEFAULT_DATADIR="${CMAKE_INSTALL_FULL_DATADIR}/filededup"
    FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR="${FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR}"
)
add_executable(reporter tools/reporter.cpp)
target_link_libraries(reporter PRIVATE nlohmann_json::nlohmann_json)

if(HAVE_CATALOG_STORE)
    add_library(operation_journal STATIC
        core/operation_journal.cpp
    )
    target_include_directories(operation_journal PUBLIC ${CMAKE_SOURCE_DIR}/core)
    target_link_libraries(operation_journal PUBLIC catalog_store filededup_hashing)

    add_library(catalog_interchange STATIC
        core/catalog_interchange.cpp
    )
    target_include_directories(catalog_interchange PUBLIC
        ${CMAKE_SOURCE_DIR}/core
    )
    target_link_libraries(catalog_interchange PUBLIC catalog_store filededup_foundation)

    target_link_libraries(duplicate_evaluator PRIVATE catalog_store filededup_foundation)
    target_compile_definitions(duplicate_evaluator PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)

    target_link_libraries(file_organizer PRIVATE catalog_store operation_journal)
    target_compile_definitions(file_organizer PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)

    target_link_libraries(file_renamer PRIVATE catalog_store operation_journal)
    target_compile_definitions(file_renamer PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)

    target_link_libraries(reporter PRIVATE catalog_store filededup_foundation)
    target_compile_definitions(reporter PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)
endif()

add_executable(metadata_extractor tools/metadata_extractor.cpp)
target_link_libraries(metadata_extractor PRIVATE filededup_foundation filededup_hashing)
target_compile_definitions(metadata_extractor PRIVATE
    FILEDEDUP_DEFAULT_DATADIR="${CMAKE_INSTALL_FULL_DATADIR}/filededup"
    FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR="${FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR}"
)
if(HAVE_CATALOG_STORE)
    target_link_libraries(metadata_extractor PRIVATE catalog_store)
    target_compile_definitions(metadata_extractor PRIVATE FILEDEDUP_HAVE_CATALOG_STORE=1)

    add_executable(json_to_db tools/json_to_db.cpp)
    target_link_libraries(json_to_db PRIVATE catalog_interchange catalog_store filededup_foundation)

    add_executable(db_to_json tools/db_to_json.cpp)
    target_link_libraries(db_to_json PRIVATE catalog_interchange catalog_store filededup_foundation)

    add_executable(benchmark_catalog tools/benchmark_catalog.cpp)
    target_link_libraries(benchmark_catalog PRIVATE
        duplicate_detector_core
        catalog_store
        filededup_foundation
        filededup_hashing
    )
    target_compile_definitions(benchmark_catalog PRIVATE
        FILEDEDUP_BUILD_TYPE="$<CONFIG>"
    )
endif()
set(HAVE_METADATA_EXTRACTOR TRUE)

if(BUILD_TESTING)
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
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
        DUPLICATE_EVALUATOR_EXECUTABLE="$<TARGET_FILE:duplicate_evaluator>"
    )
    add_dependencies(filededup_tests duplicate_evaluator)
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

    if(Python3_Interpreter_FOUND)
        add_test(NAME ManPages
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_manpages.py)
        add_test(NAME JsonLogFmt
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_jsonlogfmt.py)
    endif()

    if(HAVE_CATALOG_STORE)
        target_link_libraries(filededup_tests PRIVATE catalog_store operation_journal)
        target_compile_definitions(filededup_tests PRIVATE
            FILEDEDUP_HAVE_CATALOG_STORE=1
            JSON_TO_DB_EXECUTABLE="$<TARGET_FILE:json_to_db>"
            BENCHMARK_CATALOG_EXECUTABLE="$<TARGET_FILE:benchmark_catalog>"
            DUPLICATE_DETECTOR_EXECUTABLE="$<TARGET_FILE:duplicate_detector>"
            FILE_ORGANIZER_EXECUTABLE="$<TARGET_FILE:file_organizer>"
            FILE_RENAMER_EXECUTABLE="$<TARGET_FILE:file_renamer>"
            REPORTER_EXECUTABLE="$<TARGET_FILE:reporter>"
        )
        add_dependencies(filededup_tests
            json_to_db
            benchmark_catalog
            duplicate_detector
            file_organizer
            file_renamer
            reporter
        )
        add_executable(test_catalog_store tests/test_catalog_store.cpp)
        target_link_libraries(test_catalog_store PRIVATE catalog_store GTest::gtest_main)
        gtest_discover_tests(test_catalog_store)

        add_executable(test_catalog_interchange tests/test_catalog_interchange.cpp)
        target_link_libraries(test_catalog_interchange PRIVATE catalog_interchange catalog_store GTest::gtest_main)
        target_compile_definitions(test_catalog_interchange PRIVATE
            JSON_TO_DB_EXECUTABLE="$<TARGET_FILE:json_to_db>"
            DB_TO_JSON_EXECUTABLE="$<TARGET_FILE:db_to_json>"
            CATALOG_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/schemas/catalog.schema.json"
        )
        add_dependencies(test_catalog_interchange json_to_db db_to_json)
        gtest_discover_tests(test_catalog_interchange)

        add_executable(test_scanner_missing tests/test_scanner_missing.cpp)
        target_link_libraries(test_scanner_missing PRIVATE catalog_store filededup_foundation GTest::gtest_main)
        target_compile_definitions(test_scanner_missing PRIVATE
            FILEDEDUP_EXECUTABLE="$<TARGET_FILE:filededup>"
            DB_TO_JSON_EXECUTABLE="$<TARGET_FILE:db_to_json>"
        )
        add_dependencies(test_scanner_missing filededup db_to_json)
        gtest_discover_tests(test_scanner_missing)

        add_executable(test_reporter_listing tests/test_reporter_listing.cpp)
        target_link_libraries(test_reporter_listing PRIVATE catalog_store GTest::gtest_main)
        target_compile_definitions(test_reporter_listing PRIVATE
            REPORTER_EXECUTABLE="$<TARGET_FILE:reporter>"
        )
        add_dependencies(test_reporter_listing reporter)
        gtest_discover_tests(test_reporter_listing)

        add_executable(test_filename_date tests/test_filename_date.cpp)
        target_link_libraries(test_filename_date PRIVATE catalog_store filededup_foundation filededup_hashing GTest::gtest_main)
        target_compile_definitions(test_filename_date PRIVATE
            FILEDEDUP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
            FILEDEDUP_HAVE_CATALOG_STORE=1
            FILE_RENAMER_EXECUTABLE="$<TARGET_FILE:file_renamer>"
        )
        add_dependencies(test_filename_date file_renamer)
        gtest_discover_tests(test_filename_date)

        add_executable(test_geo_timezone tests/test_geo_timezone.cpp)
        target_link_libraries(test_geo_timezone PRIVATE filededup_foundation GTest::gtest_main)
        gtest_discover_tests(test_geo_timezone)
    endif()
endif()

install(TARGETS
    filededup
    metadata_extractor
    duplicate_detector
    duplicate_evaluator
    file_organizer
    file_renamer
    reporter
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
if(HAVE_CATALOG_STORE)
    install(TARGETS
        json_to_db
        db_to_json
        benchmark_catalog
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
install(PROGRAMS
    tools/display_metadata.py
    tools/list_duplicates.py
    tools/progress_server.py
    tools/unzip_noclobber.py
    tools/jsonlogfmt
    DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES
    config/settings.json
    config/scoring_rules.json
    config/file_types.json
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/filededup
)
install(FILES
    schemas/inventory.schema.json
    schemas/duplicates.schema.json
    schemas/catalog.schema.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/filededup/schemas
)
# Example of the runtime-generated missing-date suggestions document
# (file_renamer writes the real one to --suggestions, default
# ./rename_suggestions.json; this installed copy is the format reference
# and the default exclude_extensions template loaded when the
# --suggestions file defines none).
install(FILES
    examples/rename_suggestions.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/filededup/examples
)
install(PROGRAMS
    misc/dedup_folder.sh
    DESTINATION ${CMAKE_INSTALL_DATADIR}/filededup/examples
)
install(FILES
    man/man1/filededup.1
    man/man1/metadata_extractor.1
    man/man1/duplicate_detector.1
    man/man1/duplicate_evaluator.1
    man/man1/file_organizer.1
    man/man1/file_renamer.1
    man/man1/reporter.1
    man/man1/display_metadata.py.1
    man/man1/display_metadata.1
    man/man1/list_duplicates.py.1
    man/man1/list_duplicates.1
    man/man1/progress_server.py.1
    man/man1/progress_server.1
    man/man1/unzip_noclobber.py.1
    man/man1/unzip_noclobber.1
    man/man1/jsonlogfmt.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
)
if(HAVE_CATALOG_STORE)
    install(FILES
        man/man1/json_to_db.1
        man/man1/db_to_json.1
        man/man1/benchmark_catalog.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
    )
endif()
install(FILES
    man/man5/filededup-settings.5
    man/man5/filededup-scoring-rules.5
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man5
)
install(FILES
    man/man7/filededup.7
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man7
)
if(FILEDEDUP_TZDATA_FILE AND EXISTS ${FILEDEDUP_TZDATA_FILE})
    install(FILES ${FILEDEDUP_TZDATA_FILE}
        DESTINATION ${CMAKE_INSTALL_DATADIR}/filededup/tzdata
        RENAME tzdata.txt
    )
endif()
