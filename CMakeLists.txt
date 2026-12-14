# Linux build of Telehands (rc-agent, rc-mcp, rc-relay).
# Windows is built with Telehands.sln (MSBuild); this file is for Linux only.
#
# Dependencies come from vcpkg in classic mode (no manifest):
#   vcpkg install libsodium nlohmann-json pcre2 cpp-httplib openssl --triplet x64-linux
# Then:  scripts/build-linux.sh      (or the cmake commands it runs)
cmake_minimum_required(VERSION 3.20)
project(Telehands LANGUAGES C CXX)

if(WIN32)
  message(FATAL_ERROR "Use Telehands.sln (MSBuild) on Windows; CMake is only for the Linux build.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Fully static binaries: one file runs on any x64 distro (glibc or musl) without installing libraries.
option(RC_FULLY_STATIC "Link everything (including libc) statically" ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin/linux-x64")

find_package(Threads REQUIRED)
find_package(unofficial-sodium CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(httplib CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(PCRE2 CONFIG REQUIRED COMPONENTS 8BIT)

# Every file that includes httplib.h must see the same configuration: the macro changes the layout of httplib's classes,
# and mixing the two (server.cpp without it, transport_posix.cpp with it) made rc-agent segfault in its first HTTPS request.
add_compile_definitions(CPPHTTPLIB_OPENSSL_SUPPORT)

set(RC_COMMON common/util.cpp common/crypto.cpp common/net.cpp
              common/transport_posix.cpp common/transport_common.cpp common/resolver_posix.cpp)
set(RC_COMMON_LIBS unofficial-sodium::sodium nlohmann_json::nlohmann_json httplib::httplib
                   OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})

function(rc_static target)
  if(RC_FULLY_STATIC)
    target_link_options(${target} PRIVATE -static)
  else()
    target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
  endif()
  target_compile_options(${target} PRIVATE -Wall -Wno-unused-parameter)
  target_link_options(${target} PRIVATE $<$<CONFIG:Release>:-s>)   # strip release binaries
endfunction()
# Note: the static-glibc linker warnings about getaddrinfo/getpwuid are expected. The HTTP client never calls
# them (common/resolver_posix.cpp resolves names itself, UserName() reads /etc/passwd); servers only bind numeric addresses.

# ---- rc-agent: runs on the target machine ----
add_executable(rc-agent
  agent/main.cpp agent/server.cpp agent/network.cpp agent/firewall_posix.cpp agent/tunnel.cpp agent/relay_client.cpp
  agent/tools.cpp agent/tools_shell.cpp agent/tools_fs.cpp agent/process_posix.cpp agent/tools_sys_posix.cpp
  ${RC_COMMON})
set_target_properties(rc-agent PROPERTIES OUTPUT_NAME rc-agent-linux-x64)
target_link_libraries(rc-agent PRIVATE ${RC_COMMON_LIBS} PCRE2::8BIT)
rc_static(rc-agent)

# ---- rc-mcp: the MCP server the AI agent starts ----
add_executable(rc-mcp mcp/main.cpp mcp/tools.cpp mcp/targets.cpp mcp/config.cpp ${RC_COMMON})
target_link_libraries(rc-mcp PRIVATE ${RC_COMMON_LIBS})
rc_static(rc-mcp)

# ---- rc-relay: your own relay, on a server with a public address ----
add_executable(rc-relay relay/main.cpp ${RC_COMMON})
set_target_properties(rc-relay PROPERTIES OUTPUT_NAME rc-relay-linux-x64)
target_link_libraries(rc-relay PRIVATE ${RC_COMMON_LIBS})
rc_static(rc-relay)
