cmake_minimum_required(VERSION 3.20.0)

set(ZEPHYR_BASE "${CMAKE_CURRENT_SOURCE_DIR}/zephyr" CACHE PATH "Project-local Zephyr base")
find_package(Zephyr REQUIRED HINTS ${ZEPHYR_BASE})

project(cyd_si5351_dds)

target_sources(app PRIVATE
  src/main.cpp
  src/si5351Driver.cpp
  src/shellcmds.cpp
  src/ui.cpp
)

zephyr_compile_options_ifdef(CONFIG_CPP
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)
