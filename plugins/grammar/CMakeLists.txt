# librime-grammar: ChiaKey (ck_grammar) and BopoMola (sj_grammar) word-bigram grammars for unpatched librime.
# Registers directly as librime's standard `"grammar"` component (dispatching on `grammar/component`).
project(rime-grammar)
cmake_minimum_required(VERSION 3.10)

add_library(rime-grammar-objs OBJECT
  src/grammar_module.cc
  src/ck_grammar.cc
  src/sj_grammar.cc)
set_target_properties(rime-grammar-objs PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden)
if(MSVC)
  target_compile_options(rime-grammar-objs PRIVATE /utf-8)
endif()

set(plugin_name rime-grammar PARENT_SCOPE)
set(plugin_objs $<TARGET_OBJECTS:rime-grammar-objs> PARENT_SCOPE)
set(plugin_deps ${rime_library} PARENT_SCOPE)
set(plugin_modules "word_grammar" PARENT_SCOPE)
