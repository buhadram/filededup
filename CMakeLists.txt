cmake_minimum_required(VERSION 3.16)
project(filededup LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
add_executable(filededup tools/scanner.cpp)
target_include_directories(filededup PRIVATE ${CMAKE_SOURCE_DIR}/include)

add_executable(metadata_extractor tools/metadata_extractor.cpp)
add_executable(duplicate_detector tools/duplicate_detector.cpp)
target_include_directories(duplicate_detector PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(duplicate_evaluator tools/duplicate_evaluator.cpp)
target_include_directories(duplicate_evaluator PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(file_organizer tools/file_organizer.cpp)
target_include_directories(file_organizer PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(file_renamer tools/file_renamer.cpp)
target_include_directories(file_renamer PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(reporter tools/reporter.cpp)
target_include_directories(reporter PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_include_directories(metadata_extractor PRIVATE ${CMAKE_SOURCE_DIR}/include)

add_library(cpp_exiftool STATIC
    third_party/cpp_exiftool/src/ExifTool.cpp
    third_party/cpp_exiftool/src/ExifToolPipe.cpp
    third_party/cpp_exiftool/src/TagInfo.cpp
)
target_include_directories(cpp_exiftool PUBLIC third_party/cpp_exiftool/inc)
target_link_libraries(metadata_extractor PRIVATE cpp_exiftool)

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
    target_include_directories(filededup_tests PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(filededup_tests PRIVATE GTest::gtest_main)
    target_compile_definitions(filededup_tests PRIVATE
        FILEDEDUP_EXECUTABLE="$<TARGET_FILE:filededup>"
        METADATA_EXTRACTOR_EXECUTABLE="$<TARGET_FILE:metadata_extractor>"
    )
    add_dependencies(filededup_tests metadata_extractor)
    include(GoogleTest)
    gtest_discover_tests(filededup_tests)
endif()
