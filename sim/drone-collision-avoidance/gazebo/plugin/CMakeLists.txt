cmake_minimum_required(VERSION 3.16)
project(whisk_gazebo_plugin LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT TARGET CPPZMQ::CPPZMQ)
  add_library(CPPZMQ::CPPZMQ INTERFACE IMPORTED)
endif()
find_package(gz-cmake3 REQUIRED)
find_package(gz-sim8 REQUIRED)
find_package(gz-plugin2 REQUIRED)
find_package(gz-math7 REQUIRED)
find_package(gz-transport13 REQUIRED)

add_library(whisk_drone_plugin SHARED whisk_drone_plugin.cpp)
target_link_libraries(whisk_drone_plugin
  PRIVATE
    gz-sim8::gz-sim8
    gz-plugin2::gz-plugin2
    gz-math7::gz-math7
    gz-transport13::gz-transport13
)
set_target_properties(whisk_drone_plugin PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
