cmake_minimum_required(VERSION 3.16)
project(tcp_load_balancer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(TCP_LB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
add_library(tcp_lb_build_options INTERFACE)
target_compile_options(tcp_lb_build_options INTERFACE -Wall -Wextra -Wpedantic -Werror)
if(TCP_LB_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "Sanitizers require GCC or Clang")
    endif()
    target_compile_options(tcp_lb_build_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(tcp_lb_build_options INTERFACE -fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL 1.1.1 REQUIRED)

add_library(tcp_lb_core STATIC
    listener.cpp
    proxy.cpp
    thread_pool.cpp
    network.cpp
    admin.cpp
    metrics.cpp
    http_parser.cpp
    http_io.cpp
    http_pool.cpp
    http_proxy.cpp
    http_log.cpp
    tls.cpp
    tls_proxy.cpp
    rate_limiter.cpp
    backend_health.cpp
    health_probe.cpp
    http_dispatch.cpp
)

target_include_directories(tcp_lb_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(tcp_lb_core PUBLIC Threads::Threads OpenSSL::SSL OpenSSL::Crypto tcp_lb_build_options)
add_executable(proxy main.cpp)
target_link_libraries(proxy PRIVATE tcp_lb_core)
include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_executable(exception_fixture tests/exception_fixture.cpp)
    target_link_libraries(exception_fixture PRIVATE tcp_lb_core)
    add_executable(http_parser_tests tests/http_parser_tests.cpp)
    target_link_libraries(http_parser_tests PRIVATE tcp_lb_core)
    add_test(NAME http_parser COMMAND http_parser_tests)
    add_test(NAME integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.py --binary $<TARGET_FILE:proxy>
        --fault-binary $<TARGET_FILE:exception_fixture>)
    set_tests_properties(integration PROPERTIES TIMEOUT 90)
    add_test(NAME http_integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/http_integration.py --binary $<TARGET_FILE:proxy>
        --fault-binary $<TARGET_FILE:exception_fixture>)
    set_tests_properties(http_integration PROPERTIES TIMEOUT 120)
    add_executable(tls_fixture tests/tls_fixture.cpp)
    target_link_libraries(tls_fixture PRIVATE tcp_lb_core)
    add_test(NAME tls_integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/tls_integration.py --binary $<TARGET_FILE:proxy>
        --tls-fixture $<TARGET_FILE:tls_fixture>)
    set_tests_properties(tls_integration PROPERTIES TIMEOUT 150)
    add_executable(rate_limiter_tests tests/rate_limiter_tests.cpp)
    target_link_libraries(rate_limiter_tests PRIVATE tcp_lb_core)
    add_test(NAME rate_limiter COMMAND rate_limiter_tests)
    add_test(NAME rate_limit_integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/rate_limit_integration.py --binary $<TARGET_FILE:proxy>)
    set_tests_properties(rate_limit_integration PROPERTIES TIMEOUT 150)
    add_executable(backend_health_tests tests/backend_health_tests.cpp)
    target_link_libraries(backend_health_tests PRIVATE tcp_lb_core)
    add_test(NAME backend_health COMMAND backend_health_tests)
    add_test(NAME failover_integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/failover_integration.py --binary $<TARGET_FILE:proxy>)
    set_tests_properties(failover_integration PROPERTIES TIMEOUT 180)
    add_test(NAME dispatch_integration COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/dispatch_integration.py --binary $<TARGET_FILE:proxy>)
    set_tests_properties(dispatch_integration PROPERTIES TIMEOUT 150)
endif()
