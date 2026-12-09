# Stand-alone check of the Livox lidar ids (code/lidars/LidarIdRegistry.h); needs no LiDAR SDK, GPIO or web server.
#   cmake -S test/lidar_id_registry -B build-lidar-id-test && cmake --build build-lidar-id-test
#   build-lidar-id-test/test_lidar_id_registry
# Data races: add -DCMAKE_CXX_FLAGS=-fsanitize=thread to the first command.
# The firmware build and CI do not build this test.
cmake_minimum_required(VERSION 3.13)
project(mandeye_lidar_id_registry_test CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
find_package(Threads REQUIRED)

get_filename_component(MANDEYE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)

add_executable(test_lidar_id_registry test_lidar_id_registry.cpp)
target_include_directories(test_lidar_id_registry PRIVATE ${MANDEYE_ROOT}/code)
target_link_libraries(test_lidar_id_registry PRIVATE Threads::Threads)

enable_testing()
add_test(NAME lidar_id_registry COMMAND test_lidar_id_registry)
