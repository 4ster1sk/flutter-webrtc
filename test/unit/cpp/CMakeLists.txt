cmake_minimum_required(VERSION 3.16)
project(flutter_webrtc_unit_tests CXX)

# Unit tests for the parts of the C++ layer that do not need libwebrtc or the
# Flutter embedder. Keep new tests in this directory when the code under test
# can be compiled on its own (see common/cpp/include/encoded_relay_policy.h),
# and keep those headers free of libwebrtc and flutter_linux includes so this
# stays cheap to build.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(GTest REQUIRED)
find_package(Threads REQUIRED)

add_executable(encoded_relay_policy_test encoded_relay_policy_test.cc)
target_include_directories(encoded_relay_policy_test
                           PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../..)
target_link_libraries(encoded_relay_policy_test
                      PRIVATE GTest::gtest GTest::gtest_main Threads::Threads)

enable_testing()
add_test(NAME encoded_relay_policy COMMAND encoded_relay_policy_test)
