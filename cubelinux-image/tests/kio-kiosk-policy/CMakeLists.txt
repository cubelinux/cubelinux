cmake_minimum_required(VERSION 3.16)
project(cubelinux_kio_kiosk_policy_test LANGUAGES CXX)

find_package(Qt6 REQUIRED COMPONENTS Core)

add_executable(kio-kiosk-policy-test kioskdesktopfile_policy_test.cpp)
target_compile_features(kio-kiosk-policy-test PRIVATE cxx_std_17)
target_include_directories(kio-kiosk-policy-test PRIVATE "${KIO_SOURCE_DIR}/src/gui")
target_link_libraries(kio-kiosk-policy-test PRIVATE Qt6::Core)
