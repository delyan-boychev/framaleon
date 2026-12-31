cmake_minimum_required(VERSION 3.22)
project(Framaleon VERSION 1.1.0 LANGUAGES C CXX)
set(FRAMALEON_VERSION "${PROJECT_VERSION}")   # with "-dev" between releases

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # for scripts/lint.py

find_package(Vulkan REQUIRED)
find_package(Threads REQUIRED)
find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)

# On Windows the C++ runtime is built in, so that nobody has to install it.
if(NOT CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Compute shaders: src/<module>/shaders/<name>.comp becomes <build>/shaders/<module>/<name>.spv.
set(FRAMALEON_SPIRV)
function(framaleon_shaders module)
    set(source_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/${module}/shaders")
    set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders/${module}")
    file(GLOB includes CONFIGURE_DEPENDS "${source_dir}/*.glsl" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nis/*.h")
    set(outputs)
    foreach(name IN LISTS ARGN)
        set(spv "${output_dir}/${name}.spv")
        add_custom_command(OUTPUT "${spv}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${output_dir}"
            COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 -S comp
                    "-I${CMAKE_CURRENT_SOURCE_DIR}/third_party/nis" "${source_dir}/${name}.comp" -o "${spv}"
            DEPENDS "${source_dir}/${name}.comp" ${includes}
            VERBATIM)
        list(APPEND outputs "${spv}")
    endforeach()
    set(FRAMALEON_SPIRV ${FRAMALEON_SPIRV} ${outputs} PARENT_SCOPE)
endfunction()

framaleon_shaders(color nv12_decode nv12_encode)
framaleon_shaders(post lanczos nis_upscale sharpen)
framaleon_shaders(enhance hud_prep hud_state hud_cells hud_around hud_features hud_features_shared hud_keep hud_conv
                   hud_gru hud_head hud_mask hud_exclude)
framaleon_shaders(rife downscale block_input strided_conv strided_conv_direct winograd_input winograd_gemm
                   winograd_gemm_direct winograd_output deconv_shuffle deconv_shuffle_direct
                   accumulate synthesize crop)
# synthesize.comp again, with selectable warp filters.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife/synthesize_options.spv"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife"
    COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 -S comp -DRIFE_SYNTH_OPTIONS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/synthesize.comp"
            -o "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife/synthesize_options.spv"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/synthesize.comp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/common.glsl"
    VERBATIM)
list(APPEND FRAMALEON_SPIRV "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife/synthesize_options.spv")
# The Winograd steps again, storing FP16.
foreach(name winograd_input winograd_gemm winograd_gemm_direct winograd_output)
    set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife/${name}_half.spv")
    add_custom_command(OUTPUT "${spv}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/shaders/rife"
        COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 -S comp -DHALF
                "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/${name}.comp" -o "${spv}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/${name}.comp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/common.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/winograd.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/rife/shaders/winograd_storage.glsl"
        VERBATIM)
    list(APPEND FRAMALEON_SPIRV "${spv}")
endforeach()
add_custom_target(framaleon-shaders DEPENDS ${FRAMALEON_SPIRV})

set(FRAMALEON_REPORT_URL "$ENV{FRAMALEON_REPORT_URL}" CACHE STRING "The server that reports go to (server/). Empty: the app has no reports to send")
set(FRAMALEON_UPDATE_URL "$ENV{FRAMALEON_UPDATE_URL}" CACHE STRING "The newest release's update.txt. Empty: the app does not look for updates")
configure_file(src/config.h.in config.h @ONLY)

# Vulkan structs are initialised with sType only; the other members are zero on purpose.
if(MSVC)
    set(FRAMALEON_WARNINGS /W4 /wd4100 /wd4127 /wd4244 /wd4267 /wd4324 /wd4389 /wd4456 /wd4457 /wd4458 /wd4459)
    add_compile_options(/utf-8)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        list(APPEND FRAMALEON_WARNINGS -Wno-missing-field-initializers)
    endif()
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
else()
    set(FRAMALEON_WARNINGS -Wall -Wextra -Wpedantic -Wcast-qual -Wunused-macros -Wno-missing-field-initializers
        "$<$<COMPILE_LANGUAGE:CXX>:-Wextra-semi;-Wnon-virtual-dtor;-Woverloaded-virtual;-Wsuggest-override>")
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND FRAMALEON_WARNINGS -Wshadow=local -Wduplicated-cond -Wlogical-op)
    else()
        list(APPEND FRAMALEON_WARNINGS -Wshadow)
    endif()
endif()

# GPU components shared by the worker, the tools and the live app.
add_library(framaleon_gpu STATIC
    src/vk/context.cpp src/vk/kernel.cpp src/vk/shader.cpp src/vk/resources.cpp src/vk/capabilities.cpp
    src/vk/device_choice.cpp
    src/color/converter.cpp
    src/post/upscaler.cpp src/post/sharpener.cpp
    src/enhance/hud_net.cpp
    src/resources.cpp
    src/rife/model.cpp src/rife/interpolator.cpp src/rife/kernel_choice.cpp
    src/auto_flow.cpp src/vram_estimate.cpp)
target_compile_features(framaleon_gpu PUBLIC cxx_std_20)
target_compile_options(framaleon_gpu PRIVATE ${FRAMALEON_WARNINGS})
target_include_directories(framaleon_gpu PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}")
# Not third_party/nis itself: on macOS its VERSION file would be taken for the C++ header <version>.
target_include_directories(framaleon_gpu SYSTEM PRIVATE third_party)
target_link_libraries(framaleon_gpu PUBLIC Vulkan::Vulkan)
if(APPLE)
    enable_language(OBJCXX)
    target_sources(framaleon_gpu PRIVATE src/post/metalfx.mm)
    set_source_files_properties(src/post/metalfx.mm PROPERTIES COMPILE_OPTIONS "-std=c++20;-fobjc-arc")
    target_link_libraries(framaleon_gpu PUBLIC "-framework Metal" "-framework MetalFX" "-framework Foundation")
endif()
add_dependencies(framaleon_gpu framaleon-shaders)

# CUDA and NVENC are loaded at run time. Not written for Windows yet: there FFmpeg gets the frames through a pipe.
if(WIN32)
    set(FRAMALEON_ENCODER src/encoder_config.cpp src/direct_encoder_none.cpp)
else()
    set(FRAMALEON_ENCODER src/encoder_config.cpp src/direct_encoder.cpp)
endif()
add_executable(framaleon-worker src/worker.cpp src/frame_change.cpp src/scene_cut.cpp src/frame_io.cpp
                                src/frame_pipeline.cpp src/replay.cpp ${FRAMALEON_ENCODER})
target_compile_options(framaleon-worker PRIVATE ${FRAMALEON_WARNINGS})
target_include_directories(framaleon-worker SYSTEM PRIVATE third_party/nv-codec-headers)
target_link_libraries(framaleon-worker PRIVATE framaleon_gpu Threads::Threads ${CMAKE_DL_LIBS})

add_executable(framaleon-detector-test tests/detector_test.cpp tests/scene_cut_scalar.cpp src/frame_change.cpp
                                       src/scene_cut.cpp)
target_compile_features(framaleon-detector-test PRIVATE cxx_std_20)
target_compile_options(framaleon-detector-test PRIVATE ${FRAMALEON_WARNINGS})
target_include_directories(framaleon-detector-test PRIVATE src)
target_link_libraries(framaleon-detector-test PRIVATE Threads::Threads)

add_executable(framaleon-device-test tests/device_choice_test.cpp src/vk/device_choice.cpp)
target_compile_features(framaleon-device-test PRIVATE cxx_std_20)
target_compile_options(framaleon-device-test PRIVATE ${FRAMALEON_WARNINGS})
target_include_directories(framaleon-device-test PRIVATE src)

# Test tools.
add_executable(framaleon-rife src/tools/rife_cli.cpp)
target_compile_options(framaleon-rife PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-rife PRIVATE framaleon_gpu)

add_executable(framaleon-hudnet src/tools/hudnet_cli.cpp)
target_compile_options(framaleon-hudnet PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-hudnet PRIVATE framaleon_gpu)

add_executable(framaleon-doctor src/tools/doctor.cpp)
target_compile_options(framaleon-doctor PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-doctor PRIVATE framaleon_gpu)

# Clock model and display pacing, without any GPU code.
add_library(framaleon_live STATIC src/live/clock_model.cpp src/live/pacing.cpp
                                  src/live/capture.cpp src/live/sound_buffer.cpp src/live/run_stats.cpp
                                  src/live/run_watch.cpp src/live/card_source.cpp)
target_compile_features(framaleon_live PUBLIC cxx_std_20)
target_compile_options(framaleon_live PRIVATE ${FRAMALEON_WARNINGS})
target_include_directories(framaleon_live PUBLIC src)
add_executable(framaleon-display-fit src/tools/display_fit_cli.cpp)
target_compile_options(framaleon-display-fit PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-display-fit PRIVATE framaleon_live)
add_executable(framaleon-clock-test tests/clock_model_test.cpp)
target_compile_options(framaleon-clock-test PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-clock-test PRIVATE framaleon_live)
add_executable(framaleon-pacing-test tests/pacing_test.cpp)
target_compile_options(framaleon-pacing-test PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-pacing-test PRIVATE framaleon_live)
add_executable(framaleon-stats-test tests/stats_test.cpp)
target_compile_options(framaleon-stats-test PRIVATE ${FRAMALEON_WARNINGS})
target_link_libraries(framaleon-stats-test PRIVATE framaleon_live)

# The live app. Built only when SDL3 and FFmpeg's development files are found.
option(FRAMALEON_LIVE "Build framaleon-live when SDL3 and FFmpeg are available" ON)
if(FRAMALEON_LIVE)
    find_package(SDL3 3.2 CONFIG QUIET COMPONENTS SDL3)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FRAMALEON_FFMPEG QUIET IMPORTED_TARGET
                          libavformat>=59.27 libavcodec>=59.37 libavutil>=57.28 libswscale>=6.7 libswresample>=4.7)   # FFmpeg 5.1
    endif()
    # Windows has no pkg-config: -DFFMPEG_DIR=FOLDER, with FFmpeg's include, lib and bin in it.
    file(TO_CMAKE_PATH "${FFMPEG_DIR}" FFMPEG_DIR)
    if(NOT FRAMALEON_FFMPEG_FOUND AND FFMPEG_DIR)
        set(FRAMALEON_FFMPEG_libavformat_VERSION "from ${FFMPEG_DIR}")
        add_library(PkgConfig::FRAMALEON_FFMPEG INTERFACE IMPORTED)
        target_include_directories(PkgConfig::FRAMALEON_FFMPEG INTERFACE "${FFMPEG_DIR}/include")
        set(FRAMALEON_FFMPEG_FOUND TRUE)
        foreach(name avformat avcodec avutil swscale swresample)
            find_library(FRAMALEON_${name} ${name} PATHS "${FFMPEG_DIR}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
            if(FRAMALEON_${name})
                target_link_libraries(PkgConfig::FRAMALEON_FFMPEG INTERFACE "${FRAMALEON_${name}}")
            else()
                set(FRAMALEON_FFMPEG_FOUND FALSE)
            endif()
        endforeach()
    endif()
    if(SDL3_FOUND AND FRAMALEON_FFMPEG_FOUND)
        add_library(framaleon_imgui STATIC
            third_party/imgui/imgui.cpp third_party/imgui/imgui_demo.cpp third_party/imgui/imgui_draw.cpp
            third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
            third_party/imgui/backends/imgui_impl_sdl3.cpp third_party/imgui/backends/imgui_impl_vulkan.cpp)
        target_compile_features(framaleon_imgui PUBLIC cxx_std_20)
        target_include_directories(framaleon_imgui SYSTEM PUBLIC third_party/imgui)
        # Hooks for src/live/ui_probe.cpp.
        target_compile_definitions(framaleon_imgui PUBLIC IMGUI_ENABLE_TEST_ENGINE)
        target_link_libraries(framaleon_imgui PUBLIC SDL3::SDL3 Vulkan::Vulkan)

        # Fonts are compiled in as compressed arrays.
        add_executable(framaleon-font-embed third_party/imgui/misc/fonts/binary_to_compressed_c.cpp)
        set(FRAMALEON_FONT_SOURCES)
        foreach(font DejaVuSans DejaVuSansMono)
            set(output "${CMAKE_CURRENT_BINARY_DIR}/fonts/${font}.inc")
            add_custom_command(OUTPUT "${output}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/fonts"
                COMMAND "${CMAKE_COMMAND}" "-DTOOL=${CMAKE_CROSSCOMPILING_EMULATOR};$<TARGET_FILE:framaleon-font-embed>"
                        "-DFONT=${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/${font}.ttf" -DSYMBOL=${font}
                        "-DOUTPUT=${output}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_font.cmake"
                DEPENDS framaleon-font-embed "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/${font}.ttf"
                        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_font.cmake"
                VERBATIM)
            list(APPEND FRAMALEON_FONT_SOURCES "${output}")
        endforeach()
        set(FRAMALEON_ICON "${CMAKE_CURRENT_BINARY_DIR}/icon/icon.inc")
        add_custom_command(OUTPUT "${FRAMALEON_ICON}"
            COMMAND "${CMAKE_COMMAND}" "-DFILE=${CMAKE_CURRENT_SOURCE_DIR}/assets/icon.png" "-DOUTPUT=${FRAMALEON_ICON}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake"
            DEPENDS assets/icon.png cmake/embed_file.cmake
            VERBATIM)

        add_executable(framaleon-live src/live/live_app.cpp src/live/engine.cpp src/live/presenter.cpp
                                      src/live/presenter_times.cpp src/live/file_source.cpp src/live/frame_converter.cpp
                                      src/live/media_ptr.cpp src/live/fake_capture.cpp src/live/sound.cpp src/live/report.cpp
                                      src/live/update.cpp src/live/install.cpp src/live/signature.cpp src/live/ui.cpp src/live/ui_settings.cpp src/live/ui_update.cpp src/live/ui_probe.cpp
                                      src/frame_change.cpp src/scene_cut.cpp
                                      src/frame_pipeline.cpp ${FRAMALEON_ENCODER} ${FRAMALEON_FONT_SOURCES}
                                      src/live/app_icon.cpp "${FRAMALEON_ICON}")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set(FRAMALEON_CAPTURE src/live/capture_v4l2.cpp src/live/captured_picture.cpp)
        elseif(WIN32)
            set(FRAMALEON_CAPTURE src/live/capture_mediafoundation.cpp src/live/captured_picture.cpp)
            # Windows N comes without Media Foundation. The app starts there too, only capture cards don't work.
            target_link_libraries(framaleon-live PRIVATE mf mfplat mfreadwrite mfuuid ole32 cfgmgr32 runtimeobject delayimp)
            # Without a graphics driver there is no vulkan-1.dll. The app then says so itself.
            target_link_options(framaleon-live PRIVATE /DELAYLOAD:mf.dll /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll
                                                       /DELAYLOAD:vulkan-1.dll)
        endif()
        if(FRAMALEON_CAPTURE)
            target_sources(framaleon-live PRIVATE ${FRAMALEON_CAPTURE} src/live/http.cpp)
        endif()
        if(WIN32)
            target_link_libraries(framaleon-live PRIVATE winhttp advapi32)
        endif()
        if(APPLE)
            target_sources(framaleon-live PRIVATE src/live/capture_avfoundation.mm src/live/http.mm)
            set_source_files_properties(src/live/capture_avfoundation.mm src/live/http.mm PROPERTIES COMPILE_OPTIONS "-std=c++20;-fobjc-arc")
            # What macOS shows when it asks for the camera and the microphone.
            set(plist "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Info.plist")
            target_link_options(framaleon-live PRIVATE "SHELL:-sectcreate __TEXT __info_plist \"${plist}\"")
            set_property(TARGET framaleon-live APPEND PROPERTY LINK_DEPENDS "${plist}")
            target_link_libraries(framaleon-live PRIVATE "-framework AVFoundation" "-framework CoreAudio"
                                                         "-framework CoreMedia" "-framework CoreVideo" "-framework Foundation")
        endif()
        target_include_directories(framaleon-live PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fonts" "${CMAKE_CURRENT_BINARY_DIR}/icon")
        target_compile_options(framaleon-live PRIVATE ${FRAMALEON_WARNINGS})
        target_include_directories(framaleon-live SYSTEM PRIVATE third_party/nv-codec-headers)
        target_link_libraries(framaleon-live PRIVATE framaleon_gpu framaleon_imgui framaleon_live PkgConfig::FRAMALEON_FFMPEG
                                                     Threads::Threads ${CMAKE_DL_LIBS})

        add_executable(framaleon-signature-test tests/signature_test.cpp src/live/signature.cpp)
        target_compile_options(framaleon-signature-test PRIVATE ${FRAMALEON_WARNINGS})
        target_link_libraries(framaleon-signature-test PRIVATE framaleon_live)

        # Posts and reads the way the app does.
        add_executable(framaleon-http-test tests/http_test.cpp)
        target_compile_options(framaleon-http-test PRIVATE ${FRAMALEON_WARNINGS})
        target_link_libraries(framaleon-http-test PRIVATE framaleon_live ${CMAKE_DL_LIBS})
        if(APPLE)
            target_sources(framaleon-http-test PRIVATE src/live/http.mm)
            target_link_libraries(framaleon-http-test PRIVATE "-framework Foundation")
        else()
            target_sources(framaleon-http-test PRIVATE src/live/http.cpp)
            if(WIN32)
                target_link_libraries(framaleon-http-test PRIVATE winhttp)
            endif()
        endif()

        # The capture code's test, with a fake card: a library that answers the V4L2 calls, or on Windows a part of the test.
        if(FRAMALEON_CAPTURE)
            add_executable(framaleon-capture-test tests/capture_test.cpp ${FRAMALEON_CAPTURE} src/live/frame_converter.cpp
                                                 src/live/media_ptr.cpp)
            target_compile_options(framaleon-capture-test PRIVATE ${FRAMALEON_WARNINGS})
            target_link_libraries(framaleon-capture-test PRIVATE framaleon_live PkgConfig::FRAMALEON_FFMPEG
                                                                 Threads::Threads)
            if(WIN32)
                target_sources(framaleon-capture-test PRIVATE tests/fake_mediafoundation.cpp)
                target_link_libraries(framaleon-capture-test PRIVATE mfplat mfuuid ole32 cfgmgr32 runtimeobject)
            else()
                add_library(framaleon-fake-v4l2 MODULE tests/fake_v4l2.c)
                target_link_libraries(framaleon-fake-v4l2 PRIVATE ${CMAKE_DL_LIBS})
            endif()
        endif()
        message(STATUS "framaleon-live: building (SDL3 ${SDL3_VERSION}, libavformat ${FRAMALEON_FFMPEG_libavformat_VERSION})")
    else()
        message(STATUS "framaleon-live: skipped (needs SDL3 and the libavformat, libavcodec, libavutil, libswscale and "
                       "libswresample development files)")
    endif()
endif()

if(WIN32)
    foreach(program framaleon-worker framaleon-rife framaleon-doctor framaleon-live)
        if(TARGET ${program})
            target_sources(${program} PRIVATE cmake/windows.rc)
            target_link_options(${program} PRIVATE /MANIFEST:NO)   # the .rc file has it
        endif()
    endforeach()
    # Windows looks for a program's libraries next to it.
    if(TARGET framaleon-live)
        file(GLOB libraries "${FFMPEG_DIR}/bin/*.dll")
        add_custom_command(TARGET framaleon-live POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                           $<TARGET_FILE:SDL3::SDL3> ${libraries} $<TARGET_FILE_DIR:framaleon-live> VERBATIM)
    endif()
endif()

# cmake --install build --prefix FOLDER: everything a computer without the source needs, in one folder. On Linux and macOS
# without the libraries (scripts/package.py).
install(TARGETS framaleon-worker framaleon-doctor DESTINATION .)
install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shaders" DESTINATION .)
install(DIRECTORY models DESTINATION . PATTERN README.md EXCLUDE)
# In a folder of its own: where names ignore case, #include <version> would find it.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/package/VERSION" "${FRAMALEON_VERSION}\n")
install(FILES framaleon.py README.md LICENSE THIRD_PARTY_NOTICES.md "${CMAKE_CURRENT_BINARY_DIR}/package/VERSION"
        DESTINATION .)
install(DIRECTORY docs assets DESTINATION . PATTERN "dmg*" EXCLUDE)
install(DIRECTORY third_party DESTINATION . FILES_MATCHING PATTERN "LICEN[CS]E*" PATTERN "licen[cs]e*")
if(TARGET framaleon-live)
    install(TARGETS framaleon-live DESTINATION .)
    if(APPLE)
        install(PROGRAMS installer/update_macos.sh DESTINATION .)
    endif()
    if(WIN32)
        install(FILES $<TARGET_FILE:SDL3::SDL3> ${libraries} DESTINATION .)
        install(PROGRAMS "${FFMPEG_DIR}/bin/ffmpeg.exe" "${FFMPEG_DIR}/bin/ffprobe.exe" DESTINATION .)   # for framaleon.py
        file(TO_CMAKE_PATH "${SDL3_DIR}/../LICENSE.txt" sdl_licence)
        install(FILES "${sdl_licence}" DESTINATION third_party/SDL3)
        install(FILES "${FFMPEG_DIR}/LICENSE.txt" DESTINATION third_party/FFmpeg)
    endif()
endif()
