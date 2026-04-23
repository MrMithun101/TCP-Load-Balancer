cmake_minimum_required(VERSION 3.16)
project(tcp_load_balancer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -Wall -Wextra")

add_executable(proxy
    main.cpp
    listener.cpp
    proxy.cpp
    thread_pool.cpp
    connection_pool.cpp
)

target_link_libraries(proxy pthread)