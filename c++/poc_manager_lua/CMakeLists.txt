cmake_minimum_required(VERSION 3.10)

project(main)

find_package(imgui CONFIG REQUIRED)
find_package(glfw3 CONFIG REQUIRED)
find_package(reproc++ CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(unofficial-lua CONFIG REQUIRED)
find_package(sol2 CONFIG REQUIRED)
find_package(efsw CONFIG REQUIRED)
find_package(nfd CONFIG REQUIRED)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    add_executable(main WIN32 src/main.cpp)
else()
    add_executable(main src/main.cpp)
endif()

target_link_libraries(main PRIVATE
    imgui::imgui
    glfw
    opengl32
	reproc++
	spdlog::spdlog
    sol2::sol2
    unofficial::lua::lua
	efsw::efsw
	nfd::nfd
)

set_target_properties(main PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin/$<LOWER_CASE:$<CONFIG>>"
)

# 编译完成后，自动把 GCC 运行时 DLL 复制到 exe 同级目录
if(MINGW)
    get_filename_component(MINGW_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    add_custom_command(TARGET main POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MINGW_BIN_DIR}/libstdc++-6.dll"
            "${MINGW_BIN_DIR}/libgcc_s_seh-1.dll"
            "${MINGW_BIN_DIR}/libwinpthread-1.dll"
            # "${CMAKE_SOURCE_DIR}/assets/STHeitiMedium.ttc"
            "$<TARGET_FILE_DIR:main>"

        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/scripts"
            "$<TARGET_FILE_DIR:main>/scripts"

        COMMENT "Copying MinGW runtime DLLs to output directory..."
    )
endif()
