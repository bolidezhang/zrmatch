cmake_minimum_required(VERSION 3.20)
project(zrmatch LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---- 依赖（zrqueue / zrlog / fmt 都是 header-only）----
# 默认从仓库内的 third_party/ 取，无需外部检出即可构建。
# 换环境或升级依赖时用 -DZRM_ZRQUEUE_INCLUDE_DIR=<path> 等覆盖。
set(ZRM_THIRD_PARTY_DIR     "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
set(ZRM_ZRQUEUE_INCLUDE_DIR "${ZRM_THIRD_PARTY_DIR}"                CACHE PATH "zrqueue.h 所在目录")
set(ZRM_ZRLOG_INCLUDE_DIR   "${ZRM_THIRD_PARTY_DIR}"                CACHE PATH "zrlog.h 所在目录")
set(ZRM_FMT_INCLUDE_DIR     "${ZRM_THIRD_PARTY_DIR}/fmt/include"    CACHE PATH "fmt 头文件目录")

foreach(dir ZRM_ZRQUEUE_INCLUDE_DIR ZRM_ZRLOG_INCLUDE_DIR ZRM_FMT_INCLUDE_DIR)
  if(NOT EXISTS "${${dir}}")
    message(FATAL_ERROR "${dir}=${${dir}} 不存在；请用 -D${dir}=<path> 指定")
  endif()
endforeach()

# ---- 全局编译选项 ----
add_library(zrm_flags INTERFACE)
target_include_directories(zrm_flags INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 第三方头按系统头处理：不产生本项目的告警。
target_include_directories(zrm_flags SYSTEM INTERFACE
  ${ZRM_ZRQUEUE_INCLUDE_DIR}
  ${ZRM_ZRLOG_INCLUDE_DIR}
  ${ZRM_FMT_INCLUDE_DIR})

if(MSVC)
  target_compile_options(zrm_flags INTERFACE
    /std:c++20 /W4 /permissive- /Zc:__cplusplus /Zc:preprocessor /EHsc /utf-8 /external:W0)
  # /DNDEBUG 必须显式给出：覆盖 CMAKE_CXX_FLAGS_RELEASE 会丢掉 CMake 的默认值。
  # 缺了它 zrqueue 的 SpscRingBuffer 每次 alloc/push/commit 都会跨核读写断言状态。
  #
  # 低延迟补充项：
  #   /Gw  全局数据优化（配合 /GL，把只读数据分节，减少热路径上的重定位）
  #   /Zc:inline  移除未被引用的函数/数据（配合 /GL，减小代码体、改善 i-cache）
  #   /GS-  关闭栈缓冲区安全检查（省掉热路径函数返回时的 cookie 校验）。
  #        这是安全与延迟的权衡：本服务是内部撮合、输入已在入口校验，故关闭。
  target_compile_options(zrm_flags INTERFACE
    $<$<CONFIG:Release>:/O2 /Ob2 /Oi /Ot /GL /Gw /Zc:inline /GS- /DNDEBUG>
    $<$<CONFIG:RelWithDebInfo>:/O2 /Ob2 /Gw /Zc:inline /DNDEBUG>
    $<$<CONFIG:Debug>:/Od /RTC1>)
  target_link_options(zrm_flags INTERFACE
    $<$<CONFIG:Release>:/LTCG /INCREMENTAL:NO>)
else()
  target_compile_options(zrm_flags INTERFACE -Wall -Wextra -Wpedantic)
  # -fno-plt：跨动态库调用走 GOT 直接间接调用，省一次 PLT 跳转（热路径 syscall 周边）。
  # -mtune=native：按本机微架构调度指令，但**不改变指令集**（不同于 -march=native），
  #   二进制仍可在其他 x86-64 上运行，不破坏可移植性。
  # 不默认加 -march=native：会让产物只能在本机跑，与"共享段两侧同一工具链"的部署要求冲突；
  #   需要极限性能时手动 -DCMAKE_CXX_FLAGS_RELEASE="-march=native" 覆盖。
  target_compile_options(zrm_flags INTERFACE
    $<$<CONFIG:Release>:-O3 -DNDEBUG -flto -fno-plt -mtune=native>
    $<$<CONFIG:RelWithDebInfo>:-O2 -g -DNDEBUG -fno-plt>
    $<$<CONFIG:Debug>:-O0 -g>)
  target_link_options(zrm_flags INTERFACE $<$<CONFIG:Release>:-flto>)
endif()

find_package(Threads REQUIRED)

# ---- 引擎库：配置解析、共享内存段、进程管理、三个角色 ----
add_library(zrm_engine STATIC
  src/json.cpp
  src/config_loader.cpp
  src/shm.cpp
  src/segment.cpp
  src/process.cpp
  src/affinity.cpp
  src/service.cpp)
target_link_libraries(zrm_engine PUBLIC zrm_flags Threads::Threads)

# ---- 撮合服务入口 ----
add_executable(zrmatch apps/zrmatch/main.cpp)
target_link_libraries(zrmatch PRIVATE zrm_engine)

# ---- 测试 ----
enable_testing()
add_executable(zrm_tests
  tests/test_main.cpp
  tests/test_core.cpp
  tests/test_matcher.cpp
  tests/test_diff.cpp
  tests/test_config.cpp
  tests/test_segment.cpp)
target_link_libraries(zrm_tests PRIVATE zrm_engine)
add_test(NAME zrm_tests COMMAND zrm_tests)

# ---- 内核微基准 ----
add_executable(zrm_bench benchmarks/bench.cpp)
target_link_libraries(zrm_bench PRIVATE zrm_engine)

# ---- 跨进程基准：附着到运行中的 matcher，本进程当 gateway + publisher ----
add_executable(zrm_xbench benchmarks/xproc_bench.cpp)
target_link_libraries(zrm_xbench PRIVATE zrm_engine)

# ---- 对照基准：与 zrmatch_engine 回放同一条中性命令流（--gen / --replay）----
add_executable(zrm_replay benchmarks/replay_bench.cpp)
target_link_libraries(zrm_replay PRIVATE zrm_engine)
