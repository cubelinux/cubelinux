cmake_minimum_required(VERSION 3.20)
project(cubelinux-updater LANGUAGES CXX)

find_package(ECM REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH} ${CMAKE_MODULE_PATH})

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Qml Quick QuickControls2 DBus)
find_package(KF6 REQUIRED COMPONENTS StatusNotifierItem)

add_executable(cubelinux-updater
    native/main.cpp
    native/updatecontroller.cpp
    native/updatecontroller.h
    native/systeminfo.cpp
    native/systeminfo.h
    native/updatertray.cpp
    native/updatertray.h
)
target_compile_features(cubelinux-updater PRIVATE cxx_std_20)
set_target_properties(cubelinux-updater PROPERTIES AUTOMOC ON)
target_link_libraries(cubelinux-updater PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Qml Qt6::Quick
    Qt6::QuickControls2 Qt6::DBus KF6::StatusNotifierItem
)
target_compile_definitions(cubelinux-updater PRIVATE
    CUBELINUX_UPDATER_QML_DIR="/usr/lib/cubelinux-updater/qml"
    CUBELINUX_UPDATER_BUILD_QML_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml"
    CUBELINUX_UPDATER_VERSION="0.1.0"
)
install(TARGETS cubelinux-updater RUNTIME DESTINATION bin)
install(DIRECTORY qml/ DESTINATION lib/cubelinux-updater/qml)
