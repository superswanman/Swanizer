cmake_minimum_required(VERSION 3.25)
project(Swanizer LANGUAGES C CXX)

if(NOT MSVC)
  message(FATAL_ERROR "MSVCでビルドしてください")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# 対象プロセスにランタイムのDLLを持ち込まないよう、静的リンクに統一する
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# 構成名が付くので、実際の出力先は bin/Release になる
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(SWAN_BITS 64)
else()
  set(SWAN_BITS 32)
endif()

add_library(swan_options INTERFACE)
target_compile_options(swan_options INTERFACE /W4 /WX /utf-8 /permissive-)
target_compile_definitions(swan_options INTERFACE
  UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_include_directories(swan_options INTERFACE "${CMAKE_SOURCE_DIR}/src")

add_executable(testapp WIN32 src/testapp/main.cpp)
target_link_libraries(testapp PRIVATE swan_options user32 gdi32 comdlg32 shell32 ole32)
set_target_properties(testapp PROPERTIES OUTPUT_NAME "testapp${SWAN_BITS}")

add_custom_target(targets ALL COMMAND ${CMAKE_COMMAND} -E copy_if_different
  "${CMAKE_SOURCE_DIR}/targets.txt" "${CMAKE_SOURCE_DIR}/bin/Release/targets.txt")

add_library(minhook STATIC
  third_party/minhook/src/buffer.c third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde32.c third_party/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC third_party/minhook/include)

add_library(swanhook SHARED src/hook/main.cpp src/hook/input.cpp src/hook/menu.cpp src/hook/clipboard.cpp src/hook/drop.cpp
  src/hook/swanhook.def)
target_link_libraries(swanhook PRIVATE swan_options minhook user32 gdi32 ole32)
option(SWAN_TRACE "フックの呼び出しをlogs/に記録する（調査用）" OFF)
if(SWAN_TRACE)
  target_compile_definitions(swanhook PRIVATE SWAN_TRACE)
endif()
set_target_properties(swanhook PROPERTIES OUTPUT_NAME "swanhook${SWAN_BITS}")

# 監視ツールと制御側は64bitだけ作る。32bitの対象への注入は補助のexeが行う
if(SWAN_BITS EQUAL 64)
  add_executable(monitor src/monitor/main.cpp)
  target_link_libraries(monitor PRIVATE swan_options user32)
  add_executable(swanize src/swanize/main.cpp src/swanize/mcp.cpp src/swanize/send.cpp src/swanize/session.cpp src/swanize/shot.cpp)
  target_link_libraries(swanize PRIVATE swan_options user32 advapi32 gdi32 gdiplus dwmapi shcore ole32 bcrypt runtimeobject)
else()
  add_executable(swaninject32 src/inject/main32.cpp)
  target_link_libraries(swaninject32 PRIVATE swan_options user32 advapi32)
endif()
