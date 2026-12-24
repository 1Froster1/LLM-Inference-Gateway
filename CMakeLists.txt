cmake_minimum_required(VERSION 3.10)
project(LLMInferenceGateway)

include_directories(
    base
    tcp
    log
    http
    timer
)

set(CMAKE_CXX_FLAGS "-g -Wall -Werror -std=c++20")
set(CMAKE_CXX_FLAGS_DEBUG "-O0")
set(EXECUTABLE_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/build/test/)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSONCPP jsoncpp)
link_libraries(${JSONCPP_LIBRARIES})

aux_source_directory(base SRC_LIST1)
aux_source_directory(tcp SRC_LIST2)
aux_source_directory(http SRC_LIST3)
aux_source_directory(timer SRC_LIST4)
aux_source_directory(log SRC_LIST5)

add_executable(webserver test/http_server.cpp ${SRC_LIST1} ${SRC_LIST2} ${SRC_LIST3} ${SRC_LIST4} ${SRC_LIST5})
target_link_libraries(webserver ${CMAKE_THREAD_LIBS_INIT} ${JSONCPP_LIBRARIES})

add_executable(llm_gateway gateway/main.cpp)
set_target_properties(llm_gateway PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
target_link_libraries(llm_gateway ${CMAKE_THREAD_LIBS_INIT})


option(BUILD_GATEWAY_CONSOLE "Build Qt desktop monitoring console" OFF)
if(BUILD_GATEWAY_CONSOLE)
    add_subdirectory(ui)
endif()
