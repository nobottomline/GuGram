cmake_minimum_required(VERSION 3.21)
project(VideoExportTests LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 REQUIRED COMPONENTS Core Gui)
enable_testing()
add_executable(video_export_files_test
    files_test.cpp
    ../../Telegram/SourceFiles/export/export_json_file.cpp
    ../../Telegram/SourceFiles/export/export_video_files.cpp)
target_include_directories(video_export_files_test PRIVATE ../../Telegram/SourceFiles)
target_link_libraries(video_export_files_test PRIVATE Qt6::Core)
add_test(NAME video_export_files COMMAND video_export_files_test)

add_executable(video_export_status_test
    status_test.cpp
    ../../Telegram/SourceFiles/export/export_json_file.cpp
    ../../Telegram/SourceFiles/export/export_video_status.cpp
    ../../Telegram/SourceFiles/export/export_video_badge.cpp
    ../../Telegram/SourceFiles/export/export_video_files.cpp)
target_include_directories(video_export_status_test PRIVATE ../../Telegram/SourceFiles)
target_link_libraries(video_export_status_test PRIVATE Qt6::Core Qt6::Gui)
add_test(NAME video_export_status COMMAND video_export_status_test)

add_executable(video_export_automation_test
    automation_test.cpp
    ../../Telegram/SourceFiles/export/export_json_file.cpp
    ../../Telegram/SourceFiles/export/export_automation_data.cpp
    ../../Telegram/SourceFiles/export/export_automation_disk.cpp
    ../../Telegram/SourceFiles/export/export_video_files.cpp
    ../../Telegram/SourceFiles/export/export_video_rich.cpp)
target_include_directories(video_export_automation_test PRIVATE ../../Telegram/SourceFiles)
target_link_libraries(video_export_automation_test PRIVATE Qt6::Core)
add_test(NAME video_export_automation COMMAND video_export_automation_test)
if(UNIX)
    add_test(NAME video_export_manifest_fifo COMMAND video_export_automation_test --manifest-fifo)
    set_tests_properties(video_export_manifest_fifo video_export_status PROPERTIES TIMEOUT 10)
endif()

add_executable(video_export_sync_test sync_test.cpp)
target_include_directories(video_export_sync_test PRIVATE sync_stubs ../../Telegram/SourceFiles)
add_test(NAME video_export_sync COMMAND video_export_sync_test)

add_executable(video_export_rich_test
    rich_test.cpp
    ../../Telegram/SourceFiles/export/export_video_rich.cpp)
target_include_directories(video_export_rich_test PRIVATE ../../Telegram/SourceFiles)
target_link_libraries(video_export_rich_test PRIVATE Qt6::Core)
add_test(NAME video_export_rich COMMAND video_export_rich_test)
