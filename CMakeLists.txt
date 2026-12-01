cmake_minimum_required(VERSION 3.16)
project(miniweb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

# 公共编译选项：-Wall -Wextra 下必须 0 warning（G0 起就是硬要求）
set(MINIWEB_WARN_FLAGS -g -O2 -Wall -Wextra)

# ===== T1 新实现：写缓冲 + EPOLLOUT 事件驱动 =====
add_executable(main_reactor main_reactor.cpp)
target_compile_definitions(main_reactor PRIVATE MINIWEB_USE_WRITEBUF=1)
target_link_libraries(main_reactor PRIVATE Threads::Threads)
target_compile_options(main_reactor PRIVATE ${MINIWEB_WARN_FLAGS})

# ===== T0 旧实现：send_all 循环 + EAGAIN 忙等 =====
# 只用于 Lead 要求的 B 组大响应基线（64KB 响应 + 旧实现）。
# 与 main_reactor 是同一个源文件、只差 MINIWEB_USE_WRITEBUF 这一个宏，
# 保证 B/C 对照实验"只差写缓冲这一项"。
add_executable(main_reactor_legacy main_reactor.cpp)
target_compile_definitions(main_reactor_legacy PRIVATE MINIWEB_USE_WRITEBUF=0)
target_link_libraries(main_reactor_legacy PRIVATE Threads::Threads)
target_compile_options(main_reactor_legacy PRIVATE ${MINIWEB_WARN_FLAGS})

# 课程实验单独编，不影响主目标
# add_executable(echo_server labs/echo_server.c)
