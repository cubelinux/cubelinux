cmake_minimum_required(VERSION 3.20)
project(cubelinux-vshell LANGUAGES CXX)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Qml Quick QuickControls2 DBus)

add_executable(cubelinux-vshell
    native/main.cpp
    native/setupcontroller.cpp
    native/setupcontroller.h
    native/vshellbackend.cpp
    native/vshellbackend.h
    native/vshellhelpers.cpp
)
target_compile_features(cubelinux-vshell PRIVATE cxx_std_20)
set_target_properties(cubelinux-vshell PROPERTIES AUTOMOC ON)
target_compile_definitions(cubelinux-vshell PRIVATE
    CUBELINUX_VSHELL_QML_DIR="/usr/lib/cubelinux-vshell/qml"
    CUBELINUX_VSHELL_BUILD_QML_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml"
    CUBELINUX_VSHELL_VERSION="0.1.0"
)
target_link_libraries(cubelinux-vshell PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Qml Qt6::Quick
    Qt6::QuickControls2 Qt6::DBus
)
install(TARGETS cubelinux-vshell RUNTIME DESTINATION bin)
install(CODE [[
    set(_cubelinux_vshell_libexec "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/libexec")
    file(MAKE_DIRECTORY "${_cubelinux_vshell_libexec}")
    file(CREATE_LINK "../bin/cubelinux-vshell" "${_cubelinux_vshell_libexec}/cubelinux-vshell-host-setup" SYMBOLIC)
    file(CREATE_LINK "../bin/cubelinux-vshell" "${_cubelinux_vshell_libexec}/cubelinux-vshell-launcher-sync" SYMBOLIC)
]])
install(DIRECTORY qml/ DESTINATION lib/cubelinux-vshell/qml)
