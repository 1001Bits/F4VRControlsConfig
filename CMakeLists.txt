cmake_minimum_required(VERSION 3.23)

# >>> Project
set(NAME "F4VRControlsConfig")
set(VERSION 1.0.0)

message(">>> Start build for '${NAME}' v${VERSION}")

# >>> Folders
set(ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(SOURCE_DIR "${ROOT_DIR}/src")
set(DATA_DIR "${ROOT_DIR}/data")
set(BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}")

# >>> Include guards
if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR ">> In-source builds not allowed.")
endif()

# >>> Setup vcpkg BEFORE project()
macro(set_from_environment VARIABLE)
  if(NOT DEFINED ${VARIABLE} AND DEFINED ENV{${VARIABLE}})
    set(${VARIABLE} $ENV{${VARIABLE}})
  endif()
endmacro()

set_from_environment(VCPKG_ROOT)
if(DEFINED VCPKG_ROOT)
  set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
  set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "")
else()
  message(FATAL_ERROR ">> Variable VCPKG_ROOT is not set!")
endif()

# >>> Locate F4VRCommonFramework (use the one from frik)
set(F4VR_COMMON_FRAMEWORK_PATH "" CACHE STRING "")
message(">>> Using F4VRCommonFramework: '${F4VR_COMMON_FRAMEWORK_PATH}'")
if(NOT EXISTS "${F4VR_COMMON_FRAMEWORK_PATH}/src/ModBase.h")
  message(FATAL_ERROR ">> F4VRCommonFramework path not found!")
endif()

# >>> Create Project
project(${NAME} VERSION ${VERSION} LANGUAGES CXX)
message(">>> Building project '${PROJECT_NAME}' v${PROJECT_VERSION}")

# >>> Build flags
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
set(Boost_USE_STATIC_RUNTIME OFF CACHE BOOL "")
set(Boost_USE_STATIC_LIBS ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)

# >>> Bring in the framework (it brings CommonLibF4 and OpenVR transitively)
add_subdirectory(${F4VR_COMMON_FRAMEWORK_PATH} "F4VRCommonFramework" EXCLUDE_FROM_ALL)

# >>> Sources
file(GLOB_RECURSE headers CONFIGURE_DEPENDS "${SOURCE_DIR}/*.h")
file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${SOURCE_DIR}/*.cpp")
source_group(TREE ${ROOT_DIR} FILES ${headers} ${sources})

# >>> Create DLL
add_library(${PROJECT_NAME} SHARED ${headers} ${sources})

target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)

target_include_directories(${PROJECT_NAME} PRIVATE
    "${SOURCE_DIR}"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    F4VRCommon::framework
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    F4SEVR_SUPPORT
)

# >>> PCH
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)

# >>> Compile options
target_compile_options(${PROJECT_NAME}
  PRIVATE
    /sdl
    /utf-8
    /Zi
    /permissive-
    /Zc:alignedNew
    /Zc:auto
    /Zc:__cplusplus
    /Zc:externConstexpr
    /Zc:preprocessor
    /external:anglebrackets
    /external:W0
    /W4
    "$<$<CONFIG:RELEASE>:/Zc:inline;/JMC-;/Ob3>"
)

target_link_options(${PROJECT_NAME}
  PRIVATE
    "$<$<CONFIG:DEBUG>:/INCREMENTAL;/OPT:NOREF;/OPT:NOICF>"
    "$<$<CONFIG:RELEASE>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF;/DEBUG:FULL>"
)

# >>> Post build - Deploy to MO2
set(DEPLOY_PATH "C:/Games/MO2/mods/F4VRControlsConfig" CACHE STRING "Deployment path")
message(">>> Deploy path: ${DEPLOY_PATH}")

add_custom_command(
    TARGET ${PROJECT_NAME}
    POST_BUILD
    COMMENT "Deploying ${PROJECT_NAME} to ${DEPLOY_PATH}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_PATH}/F4SE/Plugins"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_PATH}/F4SE"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_PATH}/MCM/Config/F4VRControlsConfig"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_PATH}/MCM/Settings"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}> "${DEPLOY_PATH}/F4SE/Plugins/"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_PDB_FILE:${PROJECT_NAME}> "${DEPLOY_PATH}/F4SE/Plugins/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${DATA_DIR}/MCM" "${DEPLOY_PATH}/MCM"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${DATA_DIR}/F4SE" "${DEPLOY_PATH}/F4SE"
)

message(">>> ${PROJECT_NAME} configured successfully")
