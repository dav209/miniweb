cmake_minimum_required(VERSION 3.16)
project(miniweb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

# 公共编译选项：-Wall -Wextra 下必须 0 warning（G0 起就是硬要求）
set(MINIWEB_WARN_FLAGS -g -O2 -Wall -Wextra)

# ===== T3 正式实现：写缓冲 + EPOLLOUT + 线程池 + eventfd 跨线程投递 =====
add_executable(main_reactor main_reactor.cpp)
target_compile_definitions(main_reactor PRIVATE MINIWEB_USE_WRITEBUF=1 MINIWEB_INLINE_BIZ=0)
target_link_libraries(main_reactor PRIVATE Threads::Threads)
target_compile_options(main_reactor PRIVATE ${MINIWEB_WARN_FLAGS})

# ===== T3 对照组：业务内联在 IO 线程执行（仅用于量化 "IO 线程做业务" 的吞吐塌方）=====
add_executable(main_reactor_inline main_reactor.cpp)
target_compile_definitions(main_reactor_inline PRIVATE MINIWEB_USE_WRITEBUF=1 MINIWEB_INLINE_BIZ=1)
target_link_libraries(main_reactor_inline PRIVATE Threads::Threads)
target_compile_options(main_reactor_inline PRIVATE ${MINIWEB_WARN_FLAGS})

# ===== T1 对照实现：旧 send_all 忙等（B/C 写缓冲对照实验用）=====
add_executable(main_reactor_legacy main_reactor.cpp)
target_compile_definitions(main_reactor_legacy PRIVATE MINIWEB_USE_WRITEBUF=0 MINIWEB_INLINE_BIZ=0)
target_link_libraries(main_reactor_legacy PRIVATE Threads::Threads)
target_compile_options(main_reactor_legacy PRIVATE ${MINIWEB_WARN_FLAGS})

# 课程实验单独编，不影响主目标
# add_executable(echo_server labs/echo_server.c)
