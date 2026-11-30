# Standalone build of tools/xex_string_xrefs.cpp (static analysis only).
# Reuses XenonUtils (Image::ParseImage) and the PowerPC disassembler already in the repo.
# The XenonRecomp headers require clang:  CC=clang CXX=clang++ cmake -S tools/xex_string_xrefs_build -B build-xrefs
cmake_minimum_required(VERSION 3.20)
project(xex_string_xrefs LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(XENON_DIR ${CMAKE_CURRENT_LIST_DIR}/../../third_party/XenonRecomp)
add_subdirectory(${XENON_DIR} xenonrecomp EXCLUDE_FROM_ALL)
add_executable(xex_string_xrefs ${CMAKE_CURRENT_LIST_DIR}/../xex_string_xrefs.cpp)
target_link_libraries(xex_string_xrefs PRIVATE XenonUtils)
