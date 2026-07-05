cmake_minimum_required(VERSION 3.16)

project(MacrohardCompiler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(pugixml STATIC
  third_party/pugixml/pugixml.cpp
)

target_include_directories(pugixml
  PUBLIC
    third_party/pugixml
)

add_executable(compiler
  src/ast.cpp
  src/diagnostic.cpp
  src/lexer.cpp
  src/main.cpp
  src/parser.cpp
  src/token.cpp
  src/xml_writer.cpp
)

target_include_directories(compiler
  PRIVATE
    src
)

target_link_libraries(compiler
  PRIVATE
    pugixml
)

if(MSVC)
  target_compile_options(compiler PRIVATE /W4)
else()
  target_compile_options(compiler PRIVATE -Wall -Wextra -pedantic)
endif()

