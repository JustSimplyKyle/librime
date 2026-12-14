# librime-pkgrammar: Project Key's sentence model as a Rime grammar (component "pk_grammar"), built inside
# librime's tree like any plugin (librime/plugins/<dir>). Needs librime with patches/librime-grammar-batch.patch.
#
# The native code comes from this repo's native/ (copied beside this file as native/) and from Project Key and
# McBopomofo, whose checkouts sources.cmake names (the flake writes it), or PROJECT_KEY_SRC / MCBOPOMOFO_SRC.
project(rime-pkgrammar)
cmake_minimum_required(VERSION 3.10)

include(${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake OPTIONAL)
if(NOT PROJECT_KEY_SRC)
  set(PROJECT_KEY_SRC "$ENV{PROJECT_KEY_SRC}")
endif()
if(NOT MCBOPOMOFO_SRC)
  set(MCBOPOMOFO_SRC "$ENV{MCBOPOMOFO_SRC}")
endif()
set(PKGRAMMAR_NATIVE "${CMAKE_CURRENT_SOURCE_DIR}/native")
if(NOT EXISTS "${PKGRAMMAR_NATIVE}/pksentence.cpp")
  set(PKGRAMMAR_NATIVE "${CMAKE_CURRENT_SOURCE_DIR}/../native")
endif()

# Project Key's code needs C++20, and librime's headers do not compile as C++20: the two meet only through
# pksentence.h's C ABI.
add_library(rime-pkgrammar-objs OBJECT src/pk_grammar.cc src/sj_grammar.cc src/ck_grammar.cc)
target_include_directories(rime-pkgrammar-objs PRIVATE "${PKGRAMMAR_NATIVE}")
# Rime composes the whole input again at every key, and the beam reads about 30 lines a position: Project Key's
# cache of 256 nodes (26 KB each) would drop the earlier positions' lines before the next key reads them again.
# The grammar's copy of SentenceModel gets a cache of PKGRAMMAR_CACHE_NODES.
set(PKGRAMMAR_CACHE_NODES 2048 CACHE STRING "Nodes the grammar's model cache keeps (26 KB each)")
set(PKGRAMMAR_MODEL_DIR "${CMAKE_CURRENT_BINARY_DIR}/sentence-model")
foreach(file SentenceModel.h SentenceModel.cpp)
  file(READ "${PROJECT_KEY_SRC}/core/engine/${file}" text)
  if(file STREQUAL "SentenceModel.h")
    string(REPLACE "kCacheSize = 256;" "kCacheSize = ${PKGRAMMAR_CACHE_NODES};" changed "${text}")
    if(changed STREQUAL text)
      message(FATAL_ERROR "SentenceModel.h has no `kCacheSize = 256;` to change")
    endif()
    set(text "${changed}")
  endif()
  file(WRITE "${PKGRAMMAR_MODEL_DIR}/${file}" "${text}")
endforeach()
add_library(rime-pkgrammar-model-objs OBJECT
  "${PKGRAMMAR_NATIVE}/pksentence.cpp"
  "${PKGRAMMAR_NATIVE}/projectkey_scorer.cpp"
  "${PKGRAMMAR_MODEL_DIR}/SentenceModel.cpp"
  "${MCBOPOMOFO_SRC}/Source/Engine/MemoryMappedFile.cpp")
target_include_directories(rime-pkgrammar-model-objs BEFORE PRIVATE "${PKGRAMMAR_MODEL_DIR}")
target_include_directories(rime-pkgrammar-model-objs PRIVATE
  "${PKGRAMMAR_NATIVE}" "${PROJECT_KEY_SRC}/core/engine" "${MCBOPOMOFO_SRC}/Source/Engine")
set_target_properties(rime-pkgrammar-model-objs PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
set_target_properties(rime-pkgrammar-objs rime-pkgrammar-model-objs PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden)
if(WIN32)
  # Project Key's own Windows build: its POSIX shims (sys/mman.h, unistd.h) and MSVC's flags for its code.
  target_include_directories(rime-pkgrammar-model-objs BEFORE PRIVATE "${PROJECT_KEY_SRC}/platforms/windows/compat")
  target_compile_definitions(rime-pkgrammar-model-objs PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  if(MSVC)
    target_compile_options(rime-pkgrammar-model-objs PRIVATE /utf-8 /permissive-)
    target_compile_options(rime-pkgrammar-objs PRIVATE /utf-8)
  endif()
endif()

find_package(Threads REQUIRED)

set(plugin_name rime-pkgrammar PARENT_SCOPE)
set(plugin_objs $<TARGET_OBJECTS:rime-pkgrammar-objs> $<TARGET_OBJECTS:rime-pkgrammar-model-objs> PARENT_SCOPE)
set(plugin_deps ${rime_library} ${CMAKE_THREAD_LIBS_INIT} PARENT_SCOPE)
set(plugin_modules "pkgrammar" PARENT_SCOPE)
