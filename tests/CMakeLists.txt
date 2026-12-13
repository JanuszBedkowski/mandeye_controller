cmake_minimum_required(VERSION 3.13)
project(recording_tests LANGUAGES C CXX)

add_subdirectory(../3rd/LASzip LASzip EXCLUDE_FROM_ALL)
add_executable(recording_test recording.cpp
    ../code/FileSystemClient.cpp ../code/save_laz.cpp ../code/lidars/dummy/ButterLidar.cpp)
target_compile_features(recording_test PRIVATE cxx_std_17)
target_include_directories(recording_test PRIVATE ../code ../3rd/LASzip/include ../3rd/tracy/public)
target_link_libraries(recording_test PRIVATE laszip pthread)
target_compile_options(recording_test PRIVATE -UNDEBUG -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
target_link_options(recording_test PRIVATE -fsanitize=address,undefined)

enable_testing()
add_test(NAME recording_chunks COMMAND recording_test chunks)
add_test(NAME missing_directory COMMAND recording_test missing)
add_test(NAME butter_lidar COMMAND recording_test butter)
set_tests_properties(butter_lidar PROPERTIES TIMEOUT 10)
