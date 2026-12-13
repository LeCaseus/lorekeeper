cmake_minimum_required(VERSION 3.20)
project(website_api)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)

add_executable(website_api
  main.cpp
)

target_include_directories(website_api PRIVATE ${CMAKE_SOURCE_DIR})
target_compile_definitions(website_api PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(website_api PRIVATE Threads::Threads OpenSSL::SSL OpenSSL::Crypto SQLite3::SQLite3)
