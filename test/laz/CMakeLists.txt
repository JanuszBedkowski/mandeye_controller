# Stand-alone check of the return number fields written by saveLaz(); needs no LiDAR SDK, GPIO or web server.
#   cmake -S test/laz -B build-laz-test && cmake --build build-laz-test -j && build-laz-test/test_save_laz OUTDIR
# SAVE_LAZ_SOURCE: save_laz.cpp to compile (default: code/save_laz.cpp), e.g. from another commit,
# to compare the files it writes with this one.
cmake_minimum_required(VERSION 3.13)
project(mandeye_laz_test C CXX)
set(CMAKE_CXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

get_filename_component(MANDEYE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
set(SAVE_LAZ_SOURCE ${MANDEYE_ROOT}/code/save_laz.cpp CACHE FILEPATH "save_laz.cpp to test")

add_subdirectory(${MANDEYE_ROOT}/3rd/LASzip LASzip)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(NOT NLOHMANN_JSON_INCLUDE_DIR)
    message(FATAL_ERROR "nlohmann/json.hpp not found. Install: apt install nlohmann-json3-dev")
endif()

add_executable(test_save_laz test_save_laz.cpp ${SAVE_LAZ_SOURCE})
target_include_directories(test_save_laz PRIVATE
    ${MANDEYE_ROOT}/code ${MANDEYE_ROOT}/3rd/LASzip/include ${MANDEYE_ROOT}/3rd/tracy/public ${NLOHMANN_JSON_INCLUDE_DIR})
target_link_libraries(test_save_laz PRIVATE laszip)
