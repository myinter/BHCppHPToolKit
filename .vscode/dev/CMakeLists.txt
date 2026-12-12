cmake_minimum_required(VERSION 3.20)

project(BHCppHPToolKitVSCodeDebug LANGUAGES CXX)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(
    bhcpphptoolkit_vscode_example
    "${REPO_ROOT}/examples/find_package/main.cpp"
)

add_subdirectory("${REPO_ROOT}" toolkit)
target_link_libraries(bhcpphptoolkit_vscode_example PRIVATE BHCppHPToolKit::BHCppHPToolKit)
