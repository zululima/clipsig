cmake_minimum_required(VERSION 3.21)
project(clipsig LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Multimedia MultimediaWidgets)

add_executable(clipsig src/main.cpp)
target_link_libraries(clipsig PRIVATE Qt6::Widgets Qt6::Multimedia Qt6::MultimediaWidgets)
target_compile_options(clipsig PRIVATE -Wall -Wextra)
