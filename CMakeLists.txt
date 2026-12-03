cmake_minimum_required(VERSION 3.24)

# On Windows the C++ runtime is linked into the executables, so they run on a machine
# without the Visual C++ redistributable. Set before project() so that every bundled
# dependency follows it too.
option(ATLAS_REPAIR_STATIC_RUNTIME "Link the MSVC runtime statically" ON)
if(ATLAS_REPAIR_STATIC_RUNTIME)
    set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

project(atlas_repair VERSION 0.2.0 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(ATLAS_REPAIR_USE_GMP "AUTO" CACHE STRING
    "Exact arithmetic backend: ON = GMP/MPFR (faster), OFF = Boost.Multiprecision (no extra libraries), AUTO = GMP/MPFR if found")
set_property(CACHE ATLAS_REPAIR_USE_GMP PROPERTY STRINGS AUTO ON OFF)
option(ATLAS_REPAIR_BUILD_APP "Build the desktop application" ON)
option(ATLAS_REPAIR_BUILD_TESTS "Build the test suite" ON)
option(ATLAS_REPAIR_NATIVE "Optimise for the build machine's CPU; the binary may not run elsewhere" OFF)
option(ATLAS_REPAIR_FETCH_BOOST "Download Boost headers instead of using an installed Boost" OFF)

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# --- Boost (headers only; CGAL needs 1.74 or newer) ---------------------------------
# CGAL looks Boost up again by itself, and from CMake 3.30 that lookup accepts only a
# Boost CMake package. An installed Boost has one. A plain header tree (the download
# below, or an unpacked release named by BOOST_ROOT) does not, so a minimal package is
# written for it in the build directory.
set(ATLAS_REPAIR_BOOST_HEADER_TREE "")
if(ATLAS_REPAIR_FETCH_BOOST)
    FetchContent_Declare(
        boost_headers
        URL https://archives.boost.io/release/1.86.0/source/boost_1_86_0.tar.bz2
        URL_HASH SHA256=1bed88e40401b2cb7a1f76d4bab499e352fa4d0c5f31c0dbae64e24d34d7513b
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_SUBDIR "_headers_only"
    )
    FetchContent_MakeAvailable(boost_headers)
    set(ATLAS_REPAIR_BOOST_HEADER_TREE "${boost_headers_SOURCE_DIR}")
else()
    find_package(Boost 1.74 CONFIG QUIET HINTS "${BOOST_ROOT}" "$ENV{BOOST_ROOT}")
    if(NOT Boost_FOUND)
        find_path(ATLAS_REPAIR_BOOST_HEADERS NAMES boost/version.hpp
            HINTS "${BOOST_ROOT}" "$ENV{BOOST_ROOT}" "${Boost_INCLUDE_DIR}" PATH_SUFFIXES include)
        if(NOT ATLAS_REPAIR_BOOST_HEADERS)
            message(FATAL_ERROR "Boost headers 1.74 or newer were not found. Install Boost, set BOOST_ROOT to an "
                                "unpacked Boost release, or pass -DATLAS_REPAIR_FETCH_BOOST=ON to download them.")
        endif()
        set(ATLAS_REPAIR_BOOST_HEADER_TREE "${ATLAS_REPAIR_BOOST_HEADERS}")
    endif()
endif()
if(ATLAS_REPAIR_BOOST_HEADER_TREE)
    file(TO_CMAKE_PATH "${ATLAS_REPAIR_BOOST_HEADER_TREE}" ATLAS_REPAIR_BOOST_HEADER_TREE)
    file(STRINGS "${ATLAS_REPAIR_BOOST_HEADER_TREE}/boost/version.hpp" ATLAS_REPAIR_BOOST_VERSION_LINE
        REGEX "#define BOOST_VERSION [0-9]+")
    string(REGEX MATCH "[0-9]+$" ATLAS_REPAIR_BOOST_VERSION_NUMBER "${ATLAS_REPAIR_BOOST_VERSION_LINE}")
    math(EXPR ATLAS_REPAIR_BOOST_MAJOR "${ATLAS_REPAIR_BOOST_VERSION_NUMBER} / 100000")
    math(EXPR ATLAS_REPAIR_BOOST_MINOR "${ATLAS_REPAIR_BOOST_VERSION_NUMBER} / 100 % 1000")
    math(EXPR ATLAS_REPAIR_BOOST_PATCH "${ATLAS_REPAIR_BOOST_VERSION_NUMBER} % 100")
    set(ATLAS_REPAIR_BOOST_VERSION "${ATLAS_REPAIR_BOOST_MAJOR}.${ATLAS_REPAIR_BOOST_MINOR}.${ATLAS_REPAIR_BOOST_PATCH}")
    set(ATLAS_REPAIR_BOOST_PACKAGE_DIR "${CMAKE_BINARY_DIR}/boost-headers-package")
    file(WRITE "${ATLAS_REPAIR_BOOST_PACKAGE_DIR}/BoostConfig.cmake"
"# Written by the atlas-repair build for a Boost header tree that has no CMake package.
set(Boost_INCLUDE_DIRS \"${ATLAS_REPAIR_BOOST_HEADER_TREE}\")
set(Boost_LIBRARIES \"\")
set(Boost_VERSION_MAJOR ${ATLAS_REPAIR_BOOST_MAJOR})
set(Boost_VERSION_MINOR ${ATLAS_REPAIR_BOOST_MINOR})
set(Boost_VERSION_PATCH ${ATLAS_REPAIR_BOOST_PATCH})
set(Boost_VERSION_STRING \"${ATLAS_REPAIR_BOOST_VERSION}\")
if(NOT TARGET Boost::headers)
    add_library(Boost::headers INTERFACE IMPORTED)
    set_target_properties(Boost::headers PROPERTIES INTERFACE_INCLUDE_DIRECTORIES \"${ATLAS_REPAIR_BOOST_HEADER_TREE}\")
endif()
if(NOT TARGET Boost::boost)
    add_library(Boost::boost INTERFACE IMPORTED)
    set_target_properties(Boost::boost PROPERTIES INTERFACE_LINK_LIBRARIES Boost::headers)
endif()
")
    file(WRITE "${ATLAS_REPAIR_BOOST_PACKAGE_DIR}/BoostConfigVersion.cmake"
"set(PACKAGE_VERSION \"${ATLAS_REPAIR_BOOST_VERSION}\")
if(PACKAGE_VERSION VERSION_LESS PACKAGE_FIND_VERSION)
    set(PACKAGE_VERSION_COMPATIBLE FALSE)
else()
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
    if(PACKAGE_VERSION VERSION_EQUAL PACKAGE_FIND_VERSION)
        set(PACKAGE_VERSION_EXACT TRUE)
    endif()
endif()
")
    set(Boost_DIR "${ATLAS_REPAIR_BOOST_PACKAGE_DIR}" CACHE PATH "Boost CMake package" FORCE)
    find_package(Boost 1.74 CONFIG REQUIRED)
endif()
message(STATUS "[atlas-repair] Boost ${Boost_VERSION}: ${Boost_DIR}")

# --- GMP / MPFR (optional) ----------------------------------------------------------
set(ATLAS_REPAIR_GMP_FOUND FALSE)
if(NOT ATLAS_REPAIR_USE_GMP STREQUAL "OFF")
    find_path(GMP_INCLUDE_DIR NAMES gmp.h)
    find_library(GMP_LIBRARIES NAMES gmp libgmp-10 mpir)
    find_path(MPFR_INCLUDE_DIR NAMES mpfr.h)
    find_library(MPFR_LIBRARIES NAMES mpfr libmpfr-4 libmpfr-6)
    if(GMP_INCLUDE_DIR AND GMP_LIBRARIES AND MPFR_INCLUDE_DIR AND MPFR_LIBRARIES)
        set(ATLAS_REPAIR_GMP_FOUND TRUE)
    elseif(ATLAS_REPAIR_USE_GMP STREQUAL "ON")
        message(FATAL_ERROR "ATLAS_REPAIR_USE_GMP=ON but GMP and MPFR were not both found")
    endif()
endif()
if(ATLAS_REPAIR_GMP_FOUND)
    set(CGAL_DISABLE_GMP OFF CACHE BOOL "" FORCE)
    message(STATUS "[atlas-repair] exact arithmetic: GMP/MPFR")
else()
    set(CGAL_DISABLE_GMP ON CACHE BOOL "" FORCE)
    message(STATUS "[atlas-repair] exact arithmetic: Boost.Multiprecision")
endif()

# --- oneTBB 2021.13.0 (Apache-2.0), linked statically --------------------------------
set(TBB_TEST OFF CACHE BOOL "" FORCE)
set(TBB_EXAMPLES OFF CACHE BOOL "" FORCE)
set(TBB_STRICT OFF CACHE BOOL "" FORCE)
set(TBBMALLOC_BUILD OFF CACHE BOOL "" FORCE)
set(ATLAS_REPAIR_SAVED_SHARED "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(
    TBB
    URL https://github.com/oneapi-src/oneTBB/archive/refs/tags/v2021.13.0.tar.gz
    URL_HASH SHA256=3ad5dd08954b39d113dc5b3f8a8dc6dc1fd5250032b7c491eb07aed5c94133e1
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(TBB)
set(BUILD_SHARED_LIBS "${ATLAS_REPAIR_SAVED_SHARED}")

# --- CGAL 6.2.1 (header-only; the packages used here are GPL-3.0-or-later) -----------
FetchContent_Declare(
    CGAL
    URL https://github.com/CGAL/cgal/releases/download/v6.2.1/CGAL-6.2.1-library.tar.xz
    URL_HASH SHA256=8e7ce1e30e8ffcb3e69d153c3a561bb1f38bbb4becd8e6544cbaa0fb2889af62
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR "_headers_only"
)
FetchContent_MakeAvailable(CGAL)
set(CGAL_DO_NOT_WARN_ABOUT_CMAKE_BUILD_TYPE TRUE)
find_package(CGAL 6.2.1 REQUIRED CONFIG PATHS "${cgal_SOURCE_DIR}" NO_DEFAULT_PATH)

# --- nlohmann/json 3.11.3 (MIT) ------------------------------------------------------
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

# --- Engine library ------------------------------------------------------------------
add_library(atlasrepair STATIC
    src/audit/audit.cpp
    src/core/bvh.cpp
    src/core/predicates.cpp
    src/core/weld.cpp
    src/io/mesh_io.cpp
    src/io/obj_reader.cpp
    src/io/sha256.cpp
    src/io/stl_io.cpp
    src/io/types.cpp
    src/pipeline/pipeline.cpp
    src/repair/contacts.cpp
    src/repair/deviation.cpp
    src/repair/fill.cpp
    src/repair/heal.cpp
    src/repair/mesh.cpp
    src/repair/union.cpp
)
add_library(atlas_repair::atlasrepair ALIAS atlasrepair)
target_include_directories(atlasrepair PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(atlasrepair
    PUBLIC ATLAS_REPAIR_VERSION="${PROJECT_VERSION}"
    PRIVATE CGAL_LINKED_WITH_TBB
)
target_link_libraries(atlasrepair
    PUBLIC nlohmann_json::nlohmann_json
    PRIVATE CGAL::CGAL TBB::tbb
)

function(atlas_repair_compile_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W3 /bigobj /EHsc /utf-8 /MP)
        target_compile_definitions(${target} PRIVATE NOMINMAX _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter)
        if(ATLAS_REPAIR_NATIVE)
            target_compile_options(${target} PRIVATE -march=native)
        endif()
    endif()
endfunction()
atlas_repair_compile_options(atlasrepair)

# --- Command-line tool ---------------------------------------------------------------
add_executable(atlas-repair src/cli/main.cpp)
target_link_libraries(atlas-repair PRIVATE atlasrepair)
atlas_repair_compile_options(atlas-repair)

# --- Sample generator ----------------------------------------------------------------
add_executable(atlas-repair-samples tools/make_samples.cpp)
target_link_libraries(atlas-repair-samples PRIVATE atlasrepair)
atlas_repair_compile_options(atlas-repair-samples)

# --- Desktop application -------------------------------------------------------------
if(ATLAS_REPAIR_BUILD_APP)
    add_subdirectory(app)
endif()

# --- Tests ---------------------------------------------------------------------------
if(ATLAS_REPAIR_BUILD_TESTS)
    enable_testing()
    foreach(test_name test_io test_audit test_repair)
        add_executable(${test_name} tests/${test_name}.cpp)
        # Tests reach into src/ for the internal repair headers.
        target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(${test_name} PRIVATE atlasrepair)
        atlas_repair_compile_options(${test_name})
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()

install(TARGETS atlas-repair RUNTIME DESTINATION bin)
