cmake_minimum_required(VERSION 3.25)
project(validator-consumer LANGUAGES CXX)

find_package(gyldan-validator 0.1 CONFIG REQUIRED)
add_executable(validator-consumer main.cpp)
target_link_libraries(validator-consumer PRIVATE gyldan::validator)
