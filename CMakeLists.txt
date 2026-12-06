cmake_minimum_required(VERSION 3.16)

project(cpp_cache LANGUAGES CXX)

if(WIN32)
  message(FATAL_ERROR "cpp-cache currently requires POSIX sockets and fsync")
endif()

include(CTest)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ===== cache headers (header-only) =====
add_library(cache_lib INTERFACE)
add_library(cppcache::cache ALIAS cache_lib)
target_compile_features(cache_lib INTERFACE cxx_std_20)
target_include_directories(cache_lib INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

option(CPP_CACHE_ENABLE_TSAN "Build with ThreadSanitizer" OFF)
if(CPP_CACHE_ENABLE_TSAN)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "CPP_CACHE_ENABLE_TSAN requires GCC or Clang")
  endif()
  target_compile_options(cache_lib INTERFACE
    -fsanitize=thread
    -fno-omit-frame-pointer
  )
  target_link_options(cache_lib INTERFACE -fsanitize=thread)
endif()

option(CPP_CACHE_ENABLE_ASAN
  "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(CPP_CACHE_ENABLE_ASAN)
  if(CPP_CACHE_ENABLE_TSAN)
    message(FATAL_ERROR
      "CPP_CACHE_ENABLE_ASAN and CPP_CACHE_ENABLE_TSAN cannot be combined")
  endif()
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "CPP_CACHE_ENABLE_ASAN requires GCC or Clang")
  endif()
  target_compile_options(cache_lib INTERFACE
    -fsanitize=address,undefined
    -fno-sanitize-recover=undefined
    -fno-omit-frame-pointer
  )
  target_link_options(cache_lib INTERFACE -fsanitize=address,undefined)
endif()

add_library(storage_lib STATIC
  src/storage/CachedKvStore.cpp
  src/storage/InMemoryKvStore.cpp
  src/storage/KvCodec.cpp
  src/storage/KvStateMachine.cpp
)
add_library(cppcache::storage ALIAS storage_lib)
target_link_libraries(storage_lib PUBLIC cppcache::cache)

add_library(raft_lib STATIC
  src/raft/FileRaftStorage.cpp
  src/raft/InProcessTransport.cpp
  src/raft/MemoryRaftStorage.cpp
  src/raft/RaftCore.cpp
  src/raft/RaftNode.cpp
  src/tcp/TcpKvClient.cpp
  src/tcp/TcpProtocol.cpp
  src/tcp/TcpSocket.cpp
  src/tcp/TcpTransport.cpp
)
add_library(cppcache::raft ALIAS raft_lib)
target_link_libraries(raft_lib PUBLIC cppcache::storage)

# ===== Common warnings helper =====
function(set_warnings target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4)
  else()
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

set_warnings(storage_lib)
set_warnings(raft_lib)

add_executable(cpp_cache_node app/node_main.cpp)
target_link_libraries(cpp_cache_node PRIVATE cppcache::raft)
set_warnings(cpp_cache_node)

add_executable(cpp_cache_cli app/client_main.cpp)
target_link_libraries(cpp_cache_cli PRIVATE cppcache::raft)
set_warnings(cpp_cache_cli)

option(CPP_CACHE_BUILD_BENCHMARKS "Build benchmark executables" OFF)

if(BUILD_TESTING OR CPP_CACHE_BUILD_BENCHMARKS)
  include(FetchContent)

  FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.5.4
  )

  FetchContent_MakeAvailable(Catch2)

  if(TARGET Catch2 AND TARGET Catch2WithMain)
    # Keep clangd from borrowing Catch2's flags for cpp-cache headers.
    set_property(TARGET Catch2 Catch2WithMain PROPERTY EXPORT_COMPILE_COMMANDS OFF)
  endif()

  function(add_cpp_cache_catch_executable target source project_library catch_library)
    add_executable(${target} ${source})
    if(NOT CATCH_CONFIG_COUNTER AND NOT CATCH_CONFIG_NO_COUNTER)
      # Use line numbers for test names under Clang's pedantic checks.
      target_compile_definitions(${target} PRIVATE CATCH_CONFIG_NO_COUNTER)
    endif()
    target_link_libraries(${target} PRIVATE ${project_library} ${catch_library})
    set_warnings(${target})
  endfunction()
endif()

if(CPP_CACHE_BUILD_BENCHMARKS)
  add_cpp_cache_catch_executable(cache_policy_benchmark
    tests/benchmarks/cache_policy_benchmark.test.cpp cppcache::cache
    Catch2::Catch2WithMain)
  add_cpp_cache_catch_executable(raft_benchmark
    tests/benchmarks/raft_benchmark.test.cpp cppcache::raft Catch2::Catch2)
endif()

if(BUILD_TESTING)
  list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
  include(Catch)

  add_custom_target(tests)

  function(add_cpp_cache_test test_target test_source project_library)
    add_cpp_cache_catch_executable(${test_target} ${test_source}
      ${project_library} Catch2::Catch2WithMain)
    catch_discover_tests(${test_target} DISCOVERY_MODE PRE_TEST)
    add_dependencies(tests ${test_target})
  endfunction()

  add_cpp_cache_test(arc tests/arc.test.cpp cppcache::cache)
  add_cpp_cache_test(lfu tests/lfu.test.cpp cppcache::cache)
  add_cpp_cache_test(lru tests/lru.test.cpp cppcache::cache)
  add_cpp_cache_test(storage tests/storage.test.cpp cppcache::storage)
  add_cpp_cache_test(raft tests/raft.test.cpp cppcache::raft)
  add_cpp_cache_test(raft_cluster tests/raft_cluster.test.cpp cppcache::raft)
  target_sources(raft_cluster PRIVATE tests/raft_persistence.test.cpp)
  add_cpp_cache_test(tcp_cluster tests/tcp_cluster.test.cpp cppcache::raft)
  target_include_directories(tcp_cluster PRIVATE src/tcp)
endif()
