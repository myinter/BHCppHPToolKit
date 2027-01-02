cmake_minimum_required(VERSION 3.20)

project(
    BHCppHPToolKit
    VERSION 0.2.55
    DESCRIPTION "A header-only high-performance C++ toolkit"
    LANGUAGES CXX
)

include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

add_library(BHCppHPToolKit INTERFACE)
option(BH_POOL_EXPERIMENTAL_UNBOUND "Enable experimental unbound pool caches and shard tags" OFF)
if(BH_POOL_EXPERIMENTAL_UNBOUND)
    target_compile_definitions(BHCppHPToolKit INTERFACE BH_POOL_EXPERIMENTAL_UNBOUND=1)
endif()
add_library(BHCppHPToolKit::BHCppHPToolKit ALIAS BHCppHPToolKit)

target_compile_features(BHCppHPToolKit INTERFACE cxx_std_20)
option(BH_POOL_LOCALITY_DIAGNOSTICS "Count allocations and remote frees per L3 domain" OFF)
if(BH_POOL_LOCALITY_DIAGNOSTICS)
    target_compile_definitions(BHCppHPToolKit INTERFACE BH_POOL_LOCALITY_DIAGNOSTICS=1)
endif()
find_package(Threads REQUIRED)
target_link_libraries(BHCppHPToolKit INTERFACE Threads::Threads)

target_include_directories(
    BHCppHPToolKit
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/BHCppHPToolKit>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/BHCppHPToolKit>
)

install(TARGETS BHCppHPToolKit EXPORT BHCppHPToolKitTargets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(NOT VCPKG_TARGET_TRIPLET)
    install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/${PROJECT_NAME})
endif()

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/BHCppHPToolKitConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BHCppHPToolKitConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/BHCppHPToolKitConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/BHCppHPToolKit"
)

install(
    FILES
        "${CMAKE_CURRENT_BINARY_DIR}/BHCppHPToolKitConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/BHCppHPToolKitConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/BHCppHPToolKit"
)

install(
    EXPORT BHCppHPToolKitTargets
    FILE BHCppHPToolKitTargets.cmake
    NAMESPACE BHCppHPToolKit::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/BHCppHPToolKit"
)

option(BHCPPHP_TOOLKIT_TESTS "Build toolkit tests" OFF)
add_executable(pool-locality-bench EXCLUDE_FROM_ALL tests/pool_locality_bench.cpp)
target_link_libraries(pool-locality-bench PRIVATE BHCppHPToolKit::BHCppHPToolKit)
if(BHCPPHP_TOOLKIT_TESTS)
    enable_testing()
    add_executable(toolkit-containers tests/container_regression.cpp)
    target_link_libraries(toolkit-containers PRIVATE BHCppHPToolKit::BHCppHPToolKit)
    add_test(NAME toolkit-containers COMMAND toolkit-containers)
    set_tests_properties(toolkit-containers PROPERTIES TIMEOUT 15)
    add_executable(toolkit-buffer-failure tests/buffer_failure.cpp)
    target_link_libraries(toolkit-buffer-failure PRIVATE BHCppHPToolKit::BHCppHPToolKit)
    add_test(NAME toolkit-buffer-failure COMMAND toolkit-buffer-failure)
    add_executable(toolkit-test tests/main.cpp tests/shared.cpp)
    target_link_libraries(toolkit-test PRIVATE BHCppHPToolKit::BHCppHPToolKit)
    add_test(NAME toolkit-test COMMAND toolkit-test)
    add_executable(toolkit-pool-locality tests/pool_locality.cpp)
    target_link_libraries(toolkit-pool-locality PRIVATE BHCppHPToolKit::BHCppHPToolKit)
    add_test(NAME toolkit-pool-locality COMMAND toolkit-pool-locality)
    set_tests_properties(toolkit-pool-locality PROPERTIES TIMEOUT 60)
endif()
