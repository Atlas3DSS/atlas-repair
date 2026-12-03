# Desktop application: one window, drag and drop, no installer.

# GLFW 3.4 (zlib licence)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
if(MSVC AND ATLAS_REPAIR_STATIC_RUNTIME)
    set(USE_MSVC_RUNTIME_LIBRARY_DLL OFF CACHE BOOL "" FORCE)
endif()
set(ATLAS_REPAIR_SAVED_SHARED "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(
    glfw
    URL https://github.com/glfw/glfw/releases/download/3.4/glfw-3.4.zip
    URL_HASH SHA256=b5ec004b2712fd08e8861dc271428f048775200a2df719ccf575143ba749a3e9
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(glfw)
set(BUILD_SHARED_LIBS "${ATLAS_REPAIR_SAVED_SHARED}")

# Dear ImGui 1.93.1 (MIT). It has no build system of its own; the sources are compiled here.
FetchContent_Declare(
    imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz
    URL_HASH SHA256=ab054563b427b32d3096a1bd975813d355aaabecfeb537f13cfda9d1dedfe2af
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR "_no_cmake"
)
FetchContent_MakeAvailable(imgui)

# The interface font (Roboto Medium, Apache-2.0, shipped with Dear ImGui) is compiled
# into the binary so the application is a single file.
set(ATLAS_REPAIR_FONT "${imgui_SOURCE_DIR}/misc/fonts/Roboto-Medium.ttf")
set(ATLAS_REPAIR_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${ATLAS_REPAIR_GENERATED}")
file(READ "${ATLAS_REPAIR_FONT}" ATLAS_REPAIR_FONT_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," ATLAS_REPAIR_FONT_BYTES "${ATLAS_REPAIR_FONT_HEX}")
file(WRITE "${ATLAS_REPAIR_GENERATED}/font_roboto_medium.inc" "${ATLAS_REPAIR_FONT_BYTES}\n")

set(ATLAS_REPAIR_APP_SOURCES
    main.cpp
    platform.cpp
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp"
)

if(WIN32)
    add_executable(AtlasRepair WIN32 ${ATLAS_REPAIR_APP_SOURCES})
    # A windowed program with a normal main(): no console window opens behind it.
    if(MSVC)
        target_link_options(AtlasRepair PRIVATE /ENTRY:mainCRTStartup)
    else()
        target_link_options(AtlasRepair PRIVATE -mwindows)
    endif()
    target_link_libraries(AtlasRepair PRIVATE comdlg32 shell32)
elseif(APPLE)
    add_executable(AtlasRepair MACOSX_BUNDLE ${ATLAS_REPAIR_APP_SOURCES})
    set_target_properties(AtlasRepair PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "Atlas Repair"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.atlas3dss.atlas-repair"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        # CMake's own template leaves out NSHighResolutionCapable, without which the
        # window is drawn at half resolution on Retina screens.
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
    )
else()
    add_executable(AtlasRepair ${ATLAS_REPAIR_APP_SOURCES})
endif()

target_include_directories(AtlasRepair PRIVATE
    "${imgui_SOURCE_DIR}"
    "${imgui_SOURCE_DIR}/backends"
    "${ATLAS_REPAIR_GENERATED}"
)
target_compile_definitions(AtlasRepair PRIVATE GLFW_INCLUDE_NONE)
target_link_libraries(AtlasRepair PRIVATE atlasrepair glfw)
if(MSVC)
    target_compile_options(AtlasRepair PRIVATE /W3 /EHsc /utf-8 /MP)
    target_compile_definitions(AtlasRepair PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

install(TARGETS AtlasRepair RUNTIME DESTINATION bin BUNDLE DESTINATION .)
