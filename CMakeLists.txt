cmake_minimum_required(VERSION 3.24)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "vcpkg toolchain file")
endif()

project(WinVCam LANGUAGES CXX RC)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "WinVCam requires the x64 MSVC toolchain on Windows.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Configure WinVCam with the x64 generator platform (-A x64).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_path(WIL_INCLUDE_DIR NAMES wil/result.h REQUIRED)
find_path(CPPWINRT_INCLUDE_DIR NAMES winrt/base.h REQUIRED)
find_path(STB_INCLUDE_DIR NAMES stb_image.h REQUIRED)
find_package(imgui CONFIG REQUIRED)

set(VCAM_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vcam_source")
set(FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg")

add_library(VCamSource SHARED
    "${VCAM_SOURCE_DIR}/Activator.cpp"
    "${VCAM_SOURCE_DIR}/dllmain.cpp"
    "${VCAM_SOURCE_DIR}/EnumNames.cpp"
    "${VCAM_SOURCE_DIR}/FrameGenerator.cpp"
    "${VCAM_SOURCE_DIR}/MediaSource.cpp"
    "${VCAM_SOURCE_DIR}/MediaStream.cpp"
    "${VCAM_SOURCE_DIR}/MFTools.cpp"
    "${VCAM_SOURCE_DIR}/pch.cpp"
    "${VCAM_SOURCE_DIR}/Tools.cpp"
    "${VCAM_SOURCE_DIR}/WinTrace.cpp"
    "${VCAM_SOURCE_DIR}/VCamSampleSource.rc"
    "${VCAM_SOURCE_DIR}/VCamSampleSource.def"
)

target_include_directories(VCamSource PRIVATE
    "${VCAM_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/shared"
    "${WIL_INCLUDE_DIR}"
    "${CPPWINRT_INCLUDE_DIR}"
)

target_compile_definitions(VCamSource PRIVATE
    UNICODE
    _UNICODE
    _WINDOWS
    _USRDLL
    VCAMSAMPLESOURCE_EXPORTS
)

target_compile_options(VCamSource PRIVATE /W3 /permissive- /sdl /Zc:__cplusplus)

target_link_libraries(VCamSource PRIVATE
    advapi32
    d2d1
    d3d11
    dwrite
    mf
    mfplat
    mfsensorgroup
    mfuuid
    ole32
    runtimeobject
    windowsapp
    windowscodecs
    dxgi
)

set_target_properties(VCamSource PROPERTIES
    OUTPUT_NAME "VCamSource"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

foreach(config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set_target_properties(VCamSource PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${config} "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY_${config} "${CMAKE_BINARY_DIR}/bin"
        ARCHIVE_OUTPUT_DIRECTORY_${config} "${CMAKE_BINARY_DIR}/lib"
    )
endforeach()

add_executable(WinVCam WIN32
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/sources/ImageSource.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/sources/UrlStreamSource.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/sources/VideoFileSource.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/sources/WgcSource.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/resources/resources.rc"
)

target_include_directories(WinVCam PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/shared"
    "${CMAKE_CURRENT_SOURCE_DIR}/vcam_app/resources"
    "${CPPWINRT_INCLUDE_DIR}"
    "${FFMPEG_ROOT}/include"
    "${STB_INCLUDE_DIR}"
)

target_compile_definitions(WinVCam PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_compile_options(WinVCam PRIVATE /W3 /permissive- /sdl /Zc:__cplusplus)

target_link_libraries(WinVCam PRIVATE
    imgui::imgui
    mfsensorgroup
    mfplat
    mfuuid
    d3d11
    dxgi
    d3dcompiler
    shell32
    ole32
    comdlg32
    user32
    gdi32
    runtimeobject
    windowsapp
    "${FFMPEG_ROOT}/lib/avformat.lib"
    "${FFMPEG_ROOT}/lib/avcodec.lib"
    "${FFMPEG_ROOT}/lib/avutil.lib"
    "${FFMPEG_ROOT}/lib/swscale.lib"
)

set(FFMPEG_RUNTIME_DLLS)
foreach(library avcodec avformat avutil swscale swresample)
    file(GLOB library_dlls LIST_DIRECTORIES FALSE "${FFMPEG_ROOT}/bin/${library}-*.dll")
    if(NOT library_dlls)
        message(FATAL_ERROR "No ${library} runtime DLL was found in ${FFMPEG_ROOT}/bin.")
    endif()
    list(APPEND FFMPEG_RUNTIME_DLLS ${library_dlls})
endforeach()

add_custom_command(TARGET WinVCam POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${FFMPEG_RUNTIME_DLLS}
        "$<TARGET_FILE_DIR:WinVCam>"
    COMMENT "Copying required FFmpeg runtime DLLs beside WinVCam.exe"
)

set_target_properties(WinVCam PROPERTIES
    OUTPUT_NAME "WinVCam"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

foreach(config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set_target_properties(WinVCam PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${config} "${CMAKE_BINARY_DIR}/bin"
    )
endforeach()
