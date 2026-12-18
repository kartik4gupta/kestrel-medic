cmake_minimum_required(VERSION 3.20)
project(kestrel_medic LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
option(MEDIC_SANITIZE "ASan + UBSan" OFF)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)
if(MEDIC_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# kestrel's raft + matching engine, vendored (see third_party/kestrel/VENDORED.md)
add_library(kestrel_core
  third_party/kestrel/kestrel/engine/order_book.cpp
  third_party/kestrel/kestrel/engine/exchange.cpp
  third_party/kestrel/kestrel/raft/node.cpp
)
target_include_directories(kestrel_core PUBLIC third_party/kestrel)

add_library(medic
  src/lab/lab.cpp
  src/lab/verify.cpp
  src/lab/scenarios.cpp
  src/api/session.cpp
)
target_include_directories(medic PUBLIC src third_party)
target_link_libraries(medic PUBLIC kestrel_core)

add_executable(medic-try tools/try_main.cpp)
target_link_libraries(medic-try PRIVATE medic)

enable_testing()
add_executable(medic-tests tests/test_main.cpp tests/lab_test.cpp)
target_link_libraries(medic-tests PRIVATE medic)
add_test(NAME lab COMMAND medic-tests)
