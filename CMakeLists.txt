cmake_minimum_required(VERSION 3.15)

set(VERSION "1.5.9" CACHE STRING "Self-developed PDF engine library")

# Normalize VERSION format to handle irregular inputs
if(DEFINED VERSION)
    # Extract major.minor.patch from VERSION string (e.g., from "1.5.9+u001" to "1.5.9")
    if(VERSION MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)")
        set(VERSION "${CMAKE_MATCH_1}")
    else()
        # If no valid semver found, default to "1.5.9"
        set(VERSION "1.5.9")
        message(WARNING "VERSION does not match semver format, defaulted to ${VERSION}")
    endif()
endif()

project(deepin-pdfium
    VERSION ${VERSION}
    DESCRIPTION "Self-developed PDF engine library"
    LANGUAGES CXX
)

# 未指定构建类型时按 Release：渲染引擎对优化级别敏感，无优化构建慢数倍
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 设置C++标准
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# 编译选项
add_compile_options(
    -fstack-protector-strong
    -D_FORTITY_SOURCE=1
    -z noexecstack
    -pie
    -fPIC
    -Wno-unused-parameter
)

# 添加链接选项
add_link_options(
    -z lazy
)

# Auto-detect Qt version (tries Qt6 first, falls back to Qt5)
find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core)
message(STATUS "Found Qt version: ${QT_VERSION_MAJOR}")

# Find Qt with the detected version
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core Gui)

find_package(PkgConfig REQUIRED)

# 自研引擎依赖的系统三方库（全部为发行版 deb 包，不内嵌三方源码）：
#   zlib       FlateDecode 压缩流
#   freetype2  字体解析与字形光栅化
#   libopenjp2 JPXDecode (JPEG2000)
#   libjpeg    DCTDecode (JPEG)
#   lcms2      ICC 色彩管理
#   chardet    文本编码嗅探
#   openssl    PDF 标准安全处理器 (MD5/SHA/AES/RC4)
#   fontconfig 非嵌入字体的系统回退
pkg_check_modules(DEPS REQUIRED
    chardet
    lcms2
    freetype2
    libopenjp2
    zlib
    libjpeg
    openssl
    fontconfig
)

# 自研引擎源码（dpeng：纯 C++17 内核；dpdf*.cpp：Qt 适配层，对外 API 不变）
file(GLOB_RECURSE ENGINE_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/engine/*.cpp
)

set(DEEPDF_SOURCES
    include/dpdfglobal.h
    include/dpdfdoc.h
    include/dpdfpage.h
    include/dpdfannot.h
    src/dpdfglobal.cpp
    src/dpdfdoc.cpp
    src/dpdfpage.cpp
    src/dpdfannot.cpp
    src/fpdf_compat.cpp
    ${ENGINE_SOURCES}
)

# 安装
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(INCLUDE_INSTALL_DIR ${CMAKE_INSTALL_INCLUDEDIR}/deepin-pdfium)
set(LIB_INSTALL_DIR ${CMAKE_INSTALL_LIBDIR})

set(TARGET_NAME ${PROJECT_NAME})

# 主库目标
add_library(${TARGET_NAME} SHARED ${DEEPDF_SOURCES})

set_target_properties(${TARGET_NAME} PROPERTIES
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}"
    OUTPUT_NAME "${TARGET_NAME}"
)

target_include_directories(${TARGET_NAME}
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/${TARGET_NAME}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
        ${DEPS_INCLUDE_DIRS}
)

target_link_libraries(${TARGET_NAME}
    PRIVATE
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Gui
        ${DEPS_LIBRARIES}
)

# Install library
install(TARGETS ${TARGET_NAME}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# 安装头文件
install(FILES
    include/dpdfglobal.h
    include/dpdfdoc.h
    include/dpdfpage.h
    include/dpdfannot.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${TARGET_NAME}
)

# Generate pkg-config file
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/deepin-pdfium.pc.in
    ${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.pc
    @ONLY
)

install(
    FILES ${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

configure_package_config_file(
    misc/deepin-pdfiumConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}Config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${TARGET_NAME}
    PATH_VARS INCLUDE_INSTALL_DIR LIB_INSTALL_DIR
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}Config.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${TARGET_NAME}
)

install(TARGETS ${TARGET_NAME}
    EXPORT ${TARGET_NAME}Targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(EXPORT ${TARGET_NAME}Targets
    FILE ${TARGET_NAME}Targets.cmake
    NAMESPACE deepin-pdfium::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${TARGET_NAME}
)

# 引擎自测（独立二进制，不进入发行产物）
option(BUILD_ENGINE_SELFTEST "Build engine self-test binary" OFF)
if (BUILD_ENGINE_SELFTEST)
    pkg_check_modules(PNG REQUIRED libpng)
    add_executable(engine-selftest tests/engine_selftest.cpp tests/render_regress.cpp)
    target_include_directories(engine-selftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
        ${DEPS_INCLUDE_DIRS}
        ${PNG_INCLUDE_DIRS})
    target_link_libraries(engine-selftest PRIVATE ${TARGET_NAME} ${DEPS_LIBRARIES}
        ${PNG_LIBRARIES})
    enable_testing()
    add_test(NAME engine-selftest COMMAND engine-selftest)
endif()
