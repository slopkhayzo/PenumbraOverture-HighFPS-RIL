cmake_minimum_required(VERSION 3.24)

project(
    PenumbraOvertureFpsFix
    VERSION 2.0.0
    DESCRIPTION "High-frame-rate presentation fix for Penumbra: Overture"
    LANGUAGES C CXX
)

include(CTest)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "PenumbraOverture.FPSFix supports 32-bit Windows/MSVC only")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "Configure an x86 build environment; Penumbra.exe is PE32/x86")
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static dependencies" FORCE)
add_subdirectory(third_party/minhook EXCLUDE_FROM_ALL)
set_property(TARGET minhook PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)

add_library(PenumbraOvertureFpsFix MODULE
    src/bootstrap.cpp
    src/camera_interpolation.cpp
    src/camera_runtime.cpp
    src/config.cpp
    src/dllmain.cpp
    src/entity_root_runtime.cpp
    src/frame_cadence.cpp
    src/frame_capture.cpp
    src/frame_trace.cpp
    src/guard_thunks.cpp
    src/gui_cursor_runtime.cpp
    src/hands_runtime.cpp
    src/host_validation.cpp
    src/image_trail_runtime.cpp
    src/interaction_cursor_runtime.cpp
    src/logger.cpp
    src/matrix_arena.cpp
    src/mesh_cache.cpp
    src/motion_blur_runtime.cpp
    src/mouse_preview_math.cpp
    src/particle_runtime.cpp
    src/pattern_scan.cpp
    src/pose_interpolation.cpp
    src/pose_runtime.cpp
    src/present_schedule.cpp
    src/presentation_clock.cpp
    src/post_effect_timing.cpp
    src/render_state.cpp
    src/render_state_camera.cpp
    src/render_state_concurrent.cpp
    src/render_state_lists.cpp
    src/render_state_skinning.cpp
    src/render_state_effects.cpp
    src/render_state_gui.cpp
    src/render_state_lights.cpp
    src/melee_look.cpp
    src/query_watch.cpp
    src/raw_mouse.cpp
    src/render_thread.cpp
    src/rigid_transform.cpp
    src/session_format.cpp
    src/session_runtime.cpp
    src/target_mapping.cpp
    src/telemetry.cpp
    src/world_runtime.cpp
)

target_include_directories(PenumbraOvertureFpsFix PRIVATE src)
target_compile_features(PenumbraOvertureFpsFix PRIVATE cxx_std_20)
target_compile_definitions(PenumbraOvertureFpsFix PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    PENUMBRA_OVERTURE_FPS_FIX_VERSION=L"${PROJECT_VERSION}"
)
target_compile_options(PenumbraOvertureFpsFix PRIVATE
    /W4
    /WX
    /permissive-
    /utf-8
    /Zc:preprocessor
)
target_link_options(PenumbraOvertureFpsFix PRIVATE
    /DYNAMICBASE
    /NXCOMPAT
    /GUARD:CF
    /INCREMENTAL:NO
)
target_link_libraries(PenumbraOvertureFpsFix PRIVATE minhook opengl32)
set_property(TARGET PenumbraOvertureFpsFix PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)
set_target_properties(PenumbraOvertureFpsFix PROPERTIES
    OUTPUT_NAME "PenumbraOverture.FPSFix"
    PREFIX ""
    SUFFIX ".asi"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

add_custom_command(TARGET PenumbraOvertureFpsFix POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_SOURCE_DIR}/config/PenumbraOverture.FPSFix.ini"
            "$<TARGET_FILE_DIR:PenumbraOvertureFpsFix>/PenumbraOverture.FPSFix.ini"
    VERBATIM
)

install(TARGETS PenumbraOvertureFpsFix LIBRARY DESTINATION . RUNTIME DESTINATION .)
install(FILES config/PenumbraOverture.FPSFix.ini DESTINATION .)

set(POFPS_PACKAGE_SCRIPT "${CMAKE_SOURCE_DIR}/cmake/package.cmake")
set(POFPS_PACKAGE_NAME "PenumbraOverture.FPSFix-${PROJECT_VERSION}")
add_custom_target(package_plugin_only
    COMMAND "${CMAKE_COMMAND}"
            -DMODE=plugin-only
            -DPLUGIN_FILE=$<TARGET_FILE:PenumbraOvertureFpsFix>
            -DINI_FILE=${CMAKE_SOURCE_DIR}/config/PenumbraOverture.FPSFix.ini
            -DREADME_FILE=${CMAKE_SOURCE_DIR}/packaging/README.txt
            -DMINHOOK_LICENSE_FILE=${CMAKE_SOURCE_DIR}/third_party/minhook/LICENSE.txt
            -DOUTPUT_DIR=${CMAKE_SOURCE_DIR}/dist/release/${POFPS_PACKAGE_NAME}-plugin-only
            -DARCHIVE_FILE=${CMAKE_SOURCE_DIR}/dist/${POFPS_PACKAGE_NAME}-plugin-only.zip
            -P "${POFPS_PACKAGE_SCRIPT}"
    DEPENDS PenumbraOvertureFpsFix
    VERBATIM
)

# The loader binary is kept with the ignored research material; the bundle
# target exists only where it is available.
set(POFPS_PACKAGE_UAL_X86 "${CMAKE_SOURCE_DIR}/research/tools/ultimate-asi-loader/dinput8.dll")
if(EXISTS "${POFPS_PACKAGE_UAL_X86}")
    add_custom_target(package_ultimate_asi_loader
        COMMAND "${CMAKE_COMMAND}"
                -DMODE=ultimate-asi-loader
                -DPLUGIN_FILE=$<TARGET_FILE:PenumbraOvertureFpsFix>
                -DINI_FILE=${CMAKE_SOURCE_DIR}/config/PenumbraOverture.FPSFix.ini
                -DREADME_FILE=${CMAKE_SOURCE_DIR}/packaging/README.txt
                -DMINHOOK_LICENSE_FILE=${CMAKE_SOURCE_DIR}/third_party/minhook/LICENSE.txt
                -DLOADER_FILE=${POFPS_PACKAGE_UAL_X86}
                -DNOTICE_FILE=${CMAKE_SOURCE_DIR}/packaging/THIRD-PARTY-NOTICES.txt
                -DOUTPUT_DIR=${CMAKE_SOURCE_DIR}/dist/release/${POFPS_PACKAGE_NAME}-with-Ultimate-ASI-Loader
                -DARCHIVE_FILE=${CMAKE_SOURCE_DIR}/dist/${POFPS_PACKAGE_NAME}-with-Ultimate-ASI-Loader.zip
                -P "${POFPS_PACKAGE_SCRIPT}"
        DEPENDS PenumbraOvertureFpsFix
        VERBATIM
    )
endif()

if(BUILD_TESTING)
    add_executable(frame_cadence_tests
        tests/frame_cadence_tests.cpp
        src/frame_cadence.cpp
    )
    target_include_directories(frame_cadence_tests PRIVATE src)
    target_compile_features(frame_cadence_tests PRIVATE cxx_std_20)
    target_compile_options(frame_cadence_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET frame_cadence_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME frame_cadence COMMAND frame_cadence_tests)

    add_executable(guarded_memory_tests tests/guarded_memory_tests.cpp)
    target_include_directories(guarded_memory_tests PRIVATE src)
    target_compile_features(guarded_memory_tests PRIVATE cxx_std_20)
    target_compile_definitions(guarded_memory_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(guarded_memory_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET guarded_memory_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME guarded_memory COMMAND guarded_memory_tests)

    add_executable(present_schedule_tests
        tests/present_schedule_tests.cpp
        src/present_schedule.cpp
    )
    target_include_directories(present_schedule_tests PRIVATE src)
    target_compile_features(present_schedule_tests PRIVATE cxx_std_20)
    target_compile_options(present_schedule_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET present_schedule_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME present_schedule COMMAND present_schedule_tests)

    add_executable(presentation_clock_tests
        tests/presentation_clock_tests.cpp
        src/presentation_clock.cpp
    )
    target_include_directories(presentation_clock_tests PRIVATE src)
    target_compile_features(presentation_clock_tests PRIVATE cxx_std_20)
    target_compile_options(presentation_clock_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET presentation_clock_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME presentation_clock COMMAND presentation_clock_tests)

    add_executable(camera_interpolation_tests
        tests/camera_interpolation_tests.cpp
        src/camera_interpolation.cpp
    )
    target_include_directories(camera_interpolation_tests PRIVATE src)
    target_compile_features(camera_interpolation_tests PRIVATE cxx_std_20)
    target_compile_options(camera_interpolation_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET camera_interpolation_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME camera_interpolation COMMAND camera_interpolation_tests)

    add_executable(camera_runtime_tests
        tests/camera_runtime_tests.cpp
        src/camera_runtime.cpp
        src/camera_interpolation.cpp
    )
    target_include_directories(camera_runtime_tests PRIVATE src)
    target_compile_features(camera_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(camera_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(camera_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET camera_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME camera_runtime COMMAND camera_runtime_tests)

    add_executable(world_runtime_tests
        tests/world_runtime_tests.cpp
        src/world_runtime.cpp
        src/rigid_transform.cpp
    )
    target_include_directories(world_runtime_tests PRIVATE src)
    target_compile_features(world_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(world_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(world_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET world_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME world_runtime COMMAND world_runtime_tests)

    add_executable(hands_runtime_tests
        tests/hands_runtime_tests.cpp
        src/hands_runtime.cpp
        src/rigid_transform.cpp
    )
    target_include_directories(hands_runtime_tests PRIVATE src)
    target_compile_features(hands_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(hands_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(hands_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET hands_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME hands_runtime COMMAND hands_runtime_tests)

    add_executable(entity_root_runtime_tests
        tests/entity_root_runtime_tests.cpp
        src/entity_root_runtime.cpp
        src/rigid_transform.cpp
    )
    target_include_directories(entity_root_runtime_tests PRIVATE src)
    target_compile_features(entity_root_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(entity_root_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(entity_root_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET entity_root_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME entity_root_runtime COMMAND entity_root_runtime_tests)

    add_executable(pose_interpolation_tests
        tests/pose_interpolation_tests.cpp
        src/pose_interpolation.cpp
        src/rigid_transform.cpp
    )
    target_include_directories(pose_interpolation_tests PRIVATE src)
    target_compile_features(pose_interpolation_tests PRIVATE cxx_std_20)
    target_compile_options(pose_interpolation_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET pose_interpolation_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME pose_interpolation COMMAND pose_interpolation_tests)

    add_executable(pose_runtime_tests
        tests/pose_runtime_tests.cpp
        src/pose_runtime.cpp
        src/pose_interpolation.cpp
        src/rigid_transform.cpp
    )
    target_include_directories(pose_runtime_tests PRIVATE src)
    target_compile_features(pose_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(pose_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(pose_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET pose_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME pose_runtime COMMAND pose_runtime_tests)

    add_executable(mesh_cache_tests
        tests/mesh_cache_tests.cpp
        src/mesh_cache.cpp
    )
    target_include_directories(mesh_cache_tests PRIVATE src)
    target_compile_features(mesh_cache_tests PRIVATE cxx_std_20)
    target_compile_definitions(mesh_cache_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(mesh_cache_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET mesh_cache_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME mesh_cache COMMAND mesh_cache_tests)

    add_executable(post_effect_timing_tests
        tests/post_effect_timing_tests.cpp
        src/post_effect_timing.cpp
    )
    target_include_directories(post_effect_timing_tests PRIVATE src)
    target_compile_features(post_effect_timing_tests PRIVATE cxx_std_20)
    target_compile_options(post_effect_timing_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET post_effect_timing_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME post_effect_timing COMMAND post_effect_timing_tests)

    add_executable(image_trail_runtime_tests
        tests/image_trail_runtime_tests.cpp
        src/image_trail_runtime.cpp
        src/post_effect_timing.cpp
    )
    target_include_directories(image_trail_runtime_tests PRIVATE src)
    target_compile_features(image_trail_runtime_tests PRIVATE cxx_std_20)
    target_compile_options(image_trail_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET image_trail_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME image_trail_runtime COMMAND image_trail_runtime_tests)

    add_executable(particle_runtime_tests
        tests/particle_runtime_tests.cpp
        src/particle_runtime.cpp
    )
    target_include_directories(particle_runtime_tests PRIVATE src)
    target_compile_features(particle_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(particle_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(particle_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET particle_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME particle_runtime COMMAND particle_runtime_tests)

    add_executable(motion_blur_runtime_tests
        tests/motion_blur_runtime_tests.cpp
        src/motion_blur_runtime.cpp
        src/post_effect_timing.cpp
    )
    target_include_directories(motion_blur_runtime_tests PRIVATE src)
    target_compile_features(motion_blur_runtime_tests PRIVATE cxx_std_20)
    target_compile_options(motion_blur_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET motion_blur_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME motion_blur_runtime COMMAND motion_blur_runtime_tests)

    add_executable(matrix_arena_tests
        tests/matrix_arena_tests.cpp
        src/matrix_arena.cpp
        src/rigid_transform.cpp
        src/presentation_clock.cpp
    )
    target_include_directories(matrix_arena_tests PRIVATE src)
    target_compile_features(matrix_arena_tests PRIVATE cxx_std_20)
    target_compile_options(matrix_arena_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET matrix_arena_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME matrix_arena COMMAND matrix_arena_tests)

    add_executable(guard_thunks_tests
        tests/guard_thunks_tests.cpp
        src/guard_thunks.cpp
    )
    target_include_directories(guard_thunks_tests PRIVATE src)
    target_compile_features(guard_thunks_tests PRIVATE cxx_std_20)
    target_compile_definitions(guard_thunks_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(guard_thunks_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET guard_thunks_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME guard_thunks COMMAND guard_thunks_tests)

    add_executable(session_format_tests
        tests/session_format_tests.cpp
        src/session_format.cpp
    )
    target_include_directories(session_format_tests PRIVATE src)
    target_compile_features(session_format_tests PRIVATE cxx_std_20)
    target_compile_options(session_format_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET session_format_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME session_format COMMAND session_format_tests)

    add_executable(mouse_preview_math_tests
        tests/mouse_preview_math_tests.cpp
        src/mouse_preview_math.cpp
    )
    target_include_directories(mouse_preview_math_tests PRIVATE src)
    target_compile_features(mouse_preview_math_tests PRIVATE cxx_std_20)
    target_compile_options(mouse_preview_math_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET mouse_preview_math_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME mouse_preview_math COMMAND mouse_preview_math_tests)

    add_executable(interaction_cursor_runtime_tests
        tests/interaction_cursor_runtime_tests.cpp
        src/interaction_cursor_runtime.cpp
    )
    target_include_directories(interaction_cursor_runtime_tests PRIVATE src)
    target_compile_features(interaction_cursor_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(interaction_cursor_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(interaction_cursor_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET interaction_cursor_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME interaction_cursor_runtime COMMAND interaction_cursor_runtime_tests)

    add_executable(gui_cursor_runtime_tests
        tests/gui_cursor_runtime_tests.cpp
        src/gui_cursor_runtime.cpp
        src/mouse_preview_math.cpp
    )
    target_include_directories(gui_cursor_runtime_tests PRIVATE src)
    target_compile_features(gui_cursor_runtime_tests PRIVATE cxx_std_20)
    target_compile_definitions(gui_cursor_runtime_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(gui_cursor_runtime_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET gui_cursor_runtime_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME gui_cursor_runtime COMMAND gui_cursor_runtime_tests)

    add_executable(host_validation_tests
        tests/host_validation_tests.cpp
        src/host_validation.cpp
    )
    target_include_directories(host_validation_tests PRIVATE src)
    target_compile_features(host_validation_tests PRIVATE cxx_std_20)
    target_compile_definitions(host_validation_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(host_validation_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET host_validation_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME host_validation_rejects_incompatible_host COMMAND host_validation_tests)

    add_executable(config_tests
        tests/config_tests.cpp
        src/config.cpp
    )
    target_include_directories(config_tests PRIVATE src)
    target_compile_features(config_tests PRIVATE cxx_std_20)
    target_compile_definitions(config_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(config_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET config_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME config COMMAND config_tests)

    add_executable(pattern_scan_tests
        tests/pattern_scan_tests.cpp
        src/pattern_scan.cpp
    )
    target_include_directories(pattern_scan_tests PRIVATE src)
    target_compile_features(pattern_scan_tests PRIVATE cxx_std_20)
    target_compile_options(pattern_scan_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET pattern_scan_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME pattern_scan COMMAND pattern_scan_tests)

    add_executable(raw_mouse_tests
        tests/raw_mouse_tests.cpp
        src/raw_mouse.cpp
        src/pattern_scan.cpp
        src/logger.cpp
    )
    target_include_directories(raw_mouse_tests PRIVATE src)
    target_compile_features(raw_mouse_tests PRIVATE cxx_std_20)
    target_compile_definitions(raw_mouse_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(raw_mouse_tests PRIVATE /W4 /WX /permissive- /utf-8)
    target_link_libraries(raw_mouse_tests PRIVATE user32 gdi32)
    set_property(TARGET raw_mouse_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME raw_mouse COMMAND raw_mouse_tests)

    add_executable(melee_look_tests
        tests/melee_look_tests.cpp
        src/melee_look.cpp
    )
    target_include_directories(melee_look_tests PRIVATE src)
    target_compile_features(melee_look_tests PRIVATE cxx_std_20)
    target_compile_definitions(melee_look_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(melee_look_tests PRIVATE /W4 /WX /permissive- /utf-8)
    set_property(TARGET melee_look_tests PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    add_test(NAME melee_look COMMAND melee_look_tests)

    set(POFPS_UAL_X86 "${CMAKE_SOURCE_DIR}/research/tools/ultimate-asi-loader/dinput8.dll")
    if(EXISTS "${POFPS_UAL_X86}")
        add_executable(asi_loader_smoke_host tests/asi_loader_smoke_host.cpp)
        target_compile_features(asi_loader_smoke_host PRIVATE cxx_std_20)
        target_compile_definitions(asi_loader_smoke_host PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(asi_loader_smoke_host PRIVATE /W4 /WX /permissive- /utf-8)
        target_link_libraries(asi_loader_smoke_host PRIVATE winmm)
        set_property(TARGET asi_loader_smoke_host PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )

        set(POFPS_LOADER_SMOKE_DIR "${CMAKE_BINARY_DIR}/loader-smoke")
        add_custom_target(prepare_loader_smoke ALL
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${POFPS_LOADER_SMOKE_DIR}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<TARGET_FILE:asi_loader_smoke_host>"
                    "${POFPS_LOADER_SMOKE_DIR}/asi_loader_smoke_host.exe"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<TARGET_FILE:PenumbraOvertureFpsFix>"
                    "${POFPS_LOADER_SMOKE_DIR}/PenumbraOverture.FPSFix.asi"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${CMAKE_SOURCE_DIR}/config/PenumbraOverture.FPSFix.ini"
                    "${POFPS_LOADER_SMOKE_DIR}/PenumbraOverture.FPSFix.ini"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${POFPS_UAL_X86}"
                    "${POFPS_LOADER_SMOKE_DIR}/winmm.dll"
            DEPENDS asi_loader_smoke_host PenumbraOvertureFpsFix
            VERBATIM
        )
        add_test(NAME asi_loader_winmm_smoke
            COMMAND "${CMAKE_COMMAND}"
                    "-DHOST=${POFPS_LOADER_SMOKE_DIR}/asi_loader_smoke_host.exe"
                    "-DSTAGE=${POFPS_LOADER_SMOKE_DIR}"
                    -P "${CMAKE_SOURCE_DIR}/tests/run_loader_smoke.cmake"
        )
    endif()
endif()
