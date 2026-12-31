# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.24)
project(RyGTEnhancementTests LANGUAGES C CXX)

enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
get_filename_component(SHADGT_ROOT "../.." ABSOLUTE)
set(SHADGT_FMT_INCLUDE "${SHADGT_ROOT}/externals/fmt/include" CACHE PATH "fmt headers")
set(SHADGT_MAGIC_ENUM_INCLUDE "${SHADGT_ROOT}/externals/magic_enum/include" CACHE PATH "magic_enum headers")

# REFACTOR-SGT-308: vk_rasterizer_native.cpp is split into a private header and themed parts; the
# extractors read them joined, header first, then the main file and the parts.
set(NATIVE_RASTERIZER_DIR "${SHADGT_ROOT}/src/video_core/renderer_vulkan")
set(NATIVE_RASTERIZER_SOURCES
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_internal.h"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_images.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_passes.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_writebacks.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_regions.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_one_offs.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_guest_buffers.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_targets.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_probes.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_bindings.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_buffer_areas.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_keep.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_vertices.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_sync.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_second_queue.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_draw.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_temporal.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_smooth_mirror.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_raised.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_dispatch.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_memory.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_eviction.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_present.cpp"
    "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native_reports.cpp"
)
set(NATIVE_RASTERIZER_ALL "${CMAKE_CURRENT_BINARY_DIR}/vk_rasterizer_native_all.cpp")
add_custom_command(OUTPUT "${NATIVE_RASTERIZER_ALL}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/concat_sources.py" "${NATIVE_RASTERIZER_ALL}"
        ${NATIVE_RASTERIZER_SOURCES}
    DEPENDS concat_sources.py ${NATIVE_RASTERIZER_SOURCES} VERBATIM)

foreach(name IN ITEMS shared_pipeline_policy pipeline_retention parallel_hash_fallback unique_upload_batch descriptor_update_batch allocation_pressure_retry dlssg_options dlssg_state ghost_smoothing texture_gc video_out_source tiling_specialization)
    add_executable(${name}_test ${name}_test.cpp)
    target_compile_features(${name}_test PRIVATE cxx_std_23)
    target_include_directories(${name}_test PRIVATE
        "${SHADGT_ROOT}" "${SHADGT_ROOT}/src"
        "${SHADGT_FMT_INCLUDE}" "${SHADGT_MAGIC_ENUM_INCLUDE}"
        "${CMAKE_CURRENT_BINARY_DIR}")
    if(name STREQUAL "video_out_source" OR name STREQUAL "tiling_specialization")
        target_include_directories(${name}_test PRIVATE
            "${SHADGT_ROOT}/externals/vulkan-headers/include")
    endif()
    if(MSVC)
        target_compile_options(${name}_test PRIVATE /EHsc)
        target_compile_definitions(${name}_test PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    if(name STREQUAL "parallel_hash_fallback")
        target_include_directories(${name}_test PRIVATE "${SHADGT_ROOT}/externals/xxhash")
    endif()
    if(name STREQUAL "descriptor_update_batch" OR name STREQUAL "parallel_hash_fallback" OR name STREQUAL "pipeline_retention" OR name STREQUAL "shared_pipeline_policy")
        if(MSVC)
            target_compile_options(${name}_test PRIVATE /UNDEBUG)
        else()
            target_compile_options(${name}_test PRIVATE -UNDEBUG)
        endif()
    endif()
    add_test(NAME ${name} COMMAND ${name}_test)
endforeach()

target_sources(tiling_specialization_test PRIVATE "${SHADGT_ROOT}/src/video_core/amdgpu/tiling.cpp")
target_compile_definitions(tiling_specialization_test PRIVATE FMT_HEADER_ONLY)

add_test(NAME ghost_smoothing_disabled COMMAND ghost_smoothing_test disabled)
add_test(NAME ghost_original_default COMMAND ghost_smoothing_test default)
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gc-function-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_gc.py"
        "${SHADGT_ROOT}/src/video_core/texture_cache/texture_cache.cpp"
        "${CMAKE_CURRENT_BINARY_DIR}/gc-function-under-test.inc"
    DEPENDS extract_gc.py "${SHADGT_ROOT}/src/video_core/texture_cache/texture_cache.cpp"
    VERBATIM)
target_sources(texture_gc_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gc-function-under-test.inc")
add_executable(cpu_stack_registry_test cpu_stack_registry_test.cpp)
target_compile_features(cpu_stack_registry_test PRIVATE cxx_std_23)
target_include_directories(cpu_stack_registry_test PRIVATE "${SHADGT_ROOT}")
add_executable(cpu_stack_paths_test cpu_stack_paths_test.cpp)
target_compile_features(cpu_stack_paths_test PRIVATE cxx_std_23)
target_include_directories(cpu_stack_paths_test PRIVATE "${SHADGT_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(cpu_stack_registry_test PRIVATE /UNDEBUG)
    target_compile_options(cpu_stack_paths_test PRIVATE /UNDEBUG)
else()
    target_compile_options(cpu_stack_registry_test PRIVATE -UNDEBUG)
    target_compile_options(cpu_stack_paths_test PRIVATE -UNDEBUG)
endif()
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-on.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-sort.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-copy.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-drop.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-unwatch.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-release.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_cpu_stack.py"
        "${NATIVE_RASTERIZER_ALL}"
        "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-on.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-sort.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-copy.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-drop.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-unwatch.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-release.inc"
    DEPENDS extract_cpu_stack.py "${NATIVE_RASTERIZER_ALL}"
    VERBATIM)
target_sources(cpu_stack_paths_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-on.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-sort.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-copy.inc")
add_test(NAME cpu_stack_registry COMMAND cpu_stack_registry_test)
add_test(NAME cpu_stack_paths COMMAND cpu_stack_paths_test)

add_executable(cpu_stack_retire_test cpu_stack_retire_test.cpp)
target_compile_features(cpu_stack_retire_test PRIVATE cxx_std_23)
target_include_directories(cpu_stack_retire_test PRIVATE "${SHADGT_ROOT}" "${SHADGT_ROOT}/src" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(cpu_stack_retire_test PRIVATE /UNDEBUG)
else()
    target_compile_options(cpu_stack_retire_test PRIVATE -UNDEBUG)
endif()
target_sources(cpu_stack_retire_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-on.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-sort.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-drop.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-unwatch.inc" "${CMAKE_CURRENT_BINARY_DIR}/cpu-stack-release.inc")
add_test(NAME cpu_stack_retire COMMAND cpu_stack_retire_test)

if(WIN32)
    add_executable(parallel_hash_dispatch_test
        parallel_hash_dispatch_test.cpp
        "${SHADGT_ROOT}/ryty_gpu/native/native_xxh512.c"
        "${SHADGT_ROOT}/externals/xxhash/xxhash.c")
    target_compile_features(parallel_hash_dispatch_test PRIVATE cxx_std_23)
    target_include_directories(parallel_hash_dispatch_test PRIVATE
        "${SHADGT_ROOT}" "${SHADGT_ROOT}/externals/xxhash")
    if(MSVC)
        target_compile_options(parallel_hash_dispatch_test PRIVATE /EHsc /UNDEBUG)
    else()
        target_compile_options(parallel_hash_dispatch_test PRIVATE -UNDEBUG)
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86)$")
        set_source_files_properties("${SHADGT_ROOT}/ryty_gpu/native/native_xxh512.c" PROPERTIES COMPILE_OPTIONS "-march=x86-64")
    endif()
    add_test(NAME parallel_hash_dispatch COMMAND parallel_hash_dispatch_test)
endif()

# FEAT-SGT-536: needs the renderer's Zydis and Xbyak submodules, and runs what it writes.
if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND EXISTS "${SHADGT_ROOT}/externals/zydis/dependencies/zycore/CMakeLists.txt")
    set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory("${SHADGT_ROOT}/externals/zydis" zydis EXCLUDE_FROM_ALL)
    add_executable(older_cpu_test older_cpu_test.cpp "${SHADGT_ROOT}/ryty_gpu/ryty_older_cpu.cpp")
    target_compile_features(older_cpu_test PRIVATE cxx_std_23)
    target_include_directories(older_cpu_test PRIVATE "${SHADGT_ROOT}" "${SHADGT_ROOT}/externals/xbyak")
    target_compile_options(older_cpu_test PRIVATE /EHsc)
    target_link_libraries(older_cpu_test PRIVATE Zydis)
    add_test(NAME older_cpu COMMAND older_cpu_test)
endif()

add_executable(parallel_direct_try_parts_test parallel_direct_try_parts_test.cpp)
target_compile_features(parallel_direct_try_parts_test PRIVATE cxx_std_23)
target_include_directories(parallel_direct_try_parts_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(parallel_direct_try_parts_test PRIVATE /UNDEBUG)
else()
    target_compile_options(parallel_direct_try_parts_test PRIVATE -UNDEBUG)
endif()
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/direct-try-parts-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_direct_try_parts.py"
        "${SHADGT_ROOT}/src/video_core/buffer_cache/direct_memory.cpp"
        "${CMAKE_CURRENT_BINARY_DIR}/direct-try-parts-under-test.inc"
    DEPENDS extract_direct_try_parts.py "${SHADGT_ROOT}/src/video_core/buffer_cache/direct_memory.cpp"
    VERBATIM)
target_sources(parallel_direct_try_parts_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/direct-try-parts-under-test.inc")
add_test(NAME parallel_direct_try_parts COMMAND parallel_direct_try_parts_test)

add_executable(frame_queue_trace_test frame_queue_trace_test.cpp)
target_compile_features(frame_queue_trace_test PRIVATE cxx_std_23)
target_include_directories(frame_queue_trace_test PRIVATE "${SHADGT_ROOT}/src")
if(MSVC)
    target_compile_options(frame_queue_trace_test PRIVATE /UNDEBUG)
else()
    target_compile_options(frame_queue_trace_test PRIVATE -UNDEBUG)
endif()
add_test(NAME frame_queue_trace COMMAND frame_queue_trace_test)

add_executable(frame_queue_trace_runtime_test frame_queue_trace_runtime_test.cpp "${SHADGT_ROOT}/src/common/frame_queue_trace.cpp")
target_compile_features(frame_queue_trace_runtime_test PRIVATE cxx_std_23)
target_compile_definitions(frame_queue_trace_runtime_test PRIVATE FRAME_QUEUE_TRACE_TEST)
target_include_directories(frame_queue_trace_runtime_test PRIVATE "${SHADGT_ROOT}/src")
if(MSVC)
    target_compile_options(frame_queue_trace_runtime_test PRIVATE /UNDEBUG)
else()
    target_compile_options(frame_queue_trace_runtime_test PRIVATE -UNDEBUG)
endif()
add_test(NAME frame_queue_trace_disabled COMMAND frame_queue_trace_runtime_test disabled)
add_test(NAME frame_queue_trace_runtime COMMAND frame_queue_trace_runtime_test)

# The guest ranges changed since a check (NativeRenderer::ChangeLog), as the sources have it.
add_executable(change_log_test change_log_test.cpp)
target_compile_features(change_log_test PRIVATE cxx_std_23)
target_include_directories(change_log_test PRIVATE "${SHADGT_ROOT}/src" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(change_log_test PRIVATE /EHsc /UNDEBUG)
else()
    target_compile_options(change_log_test PRIVATE -UNDEBUG)
endif()
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/change-log-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_change_log.py"
        "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native.h" "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native.cpp"
        "${CMAKE_CURRENT_BINARY_DIR}/change-log-under-test.inc"
    DEPENDS extract_change_log.py "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native.h"
        "${NATIVE_RASTERIZER_DIR}/vk_rasterizer_native.cpp" VERBATIM)
target_sources(change_log_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/change-log-under-test.inc")
add_test(NAME change_log COMMAND change_log_test)
add_executable(async_mirror_pool_test async_mirror_pool_test.cpp) # PERF-GT7-917
target_compile_features(async_mirror_pool_test PRIVATE cxx_std_23)
target_include_directories(async_mirror_pool_test PRIVATE "${SHADGT_ROOT}/src")
add_test(NAME async_mirror_pool_test COMMAND async_mirror_pool_test)

add_executable(pending_labels_test pending_labels_test.cpp) # PERF-GT7-924
target_compile_features(pending_labels_test PRIVATE cxx_std_23)
target_include_directories(pending_labels_test PRIVATE "${SHADGT_ROOT}/src" "${SHADGT_ROOT}/externals/robin-map/include")
add_test(NAME pending_labels_test COMMAND pending_labels_test)
add_executable(async_mirror_buffer_test async_mirror_buffer_test.cpp)
target_compile_features(async_mirror_buffer_test PRIVATE cxx_std_23)
target_include_directories(async_mirror_buffer_test PRIVATE "${SHADGT_ROOT}/src" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(async_mirror_buffer_test PRIVATE /UNDEBUG)
else()
    target_compile_options(async_mirror_buffer_test PRIVATE -UNDEBUG)
endif()
target_sources(async_mirror_buffer_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/direct-try-parts-under-test.inc")
add_test(NAME async_mirror_buffer COMMAND async_mirror_buffer_test)

add_executable(mirror_probe_test mirror_probe_test.cpp)
target_compile_features(mirror_probe_test PRIVATE cxx_std_23)
target_include_directories(mirror_probe_test PRIVATE "${SHADGT_ROOT}/src" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(mirror_probe_test PRIVATE /UNDEBUG)
else()
    target_compile_options(mirror_probe_test PRIVATE -UNDEBUG)
endif()
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mirror-resume-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-probe-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-merge-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-prepare-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-priority-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-requeue-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_mirror_probe.py"
        "${NATIVE_RASTERIZER_ALL}"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-resume-under-test.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-probe-under-test.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-merge-under-test.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-prepare-under-test.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-priority-under-test.inc"
        "${CMAKE_CURRENT_BINARY_DIR}/mirror-requeue-under-test.inc"
    DEPENDS extract_mirror_probe.py "${NATIVE_RASTERIZER_ALL}"
    VERBATIM)
target_sources(mirror_probe_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/direct-try-parts-under-test.inc"
    "${CMAKE_CURRENT_BINARY_DIR}/mirror-resume-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-probe-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-merge-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-prepare-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-priority-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/mirror-requeue-under-test.inc")
add_test(NAME mirror_probe COMMAND mirror_probe_test)

add_executable(gpu_timing_flag_test gpu_timing_flag_test.cpp)
target_compile_features(gpu_timing_flag_test PRIVATE cxx_std_23)
target_include_directories(gpu_timing_flag_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(gpu_timing_flag_test PRIVATE /UNDEBUG)
else()
    target_compile_options(gpu_timing_flag_test PRIVATE -UNDEBUG)
endif()
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gpu-timing-flag-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_gpu_timing_flag.py"
      "${SHADGT_ROOT}/ryty_gpu/native/rhi/rhi_vulkan.cpp" "${CMAKE_CURRENT_BINARY_DIR}/gpu-timing-flag-under-test.inc"
    DEPENDS extract_gpu_timing_flag.py "${SHADGT_ROOT}/ryty_gpu/native/rhi/rhi_vulkan.cpp" VERBATIM)
target_sources(gpu_timing_flag_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gpu-timing-flag-under-test.inc")
add_test(NAME gpu_timing_flag COMMAND gpu_timing_flag_test)

add_executable(fast_flip_wait_test fast_flip_wait_test.cpp)
target_compile_features(fast_flip_wait_test PRIVATE cxx_std_23)
target_include_directories(fast_flip_wait_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(fast_flip_wait_test PRIVATE /UNDEBUG)
else()
    target_compile_options(fast_flip_wait_test PRIVATE -UNDEBUG)
endif()
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-wait-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-eligibility-under-test.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_fast_flip_wait.py"
      "${SHADGT_ROOT}/src/core/libraries/videoout/driver.cpp" "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-wait-under-test.inc"
      "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-eligibility-under-test.inc"
    DEPENDS extract_fast_flip_wait.py "${SHADGT_ROOT}/src/core/libraries/videoout/driver.cpp" VERBATIM)
target_sources(fast_flip_wait_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-wait-under-test.inc" "${CMAKE_CURRENT_BINARY_DIR}/fast-flip-eligibility-under-test.inc")
add_test(NAME fast_flip_wait COMMAND fast_flip_wait_test)

# Keep NDEBUG: assertion-enabled fixtures cannot establish Release behavior.
add_executable(frame_queue_release_test frame_queue_release_test.cpp
    "${SHADGT_ROOT}/src/common/frame_queue_trace.cpp")
target_compile_features(frame_queue_release_test PRIVATE cxx_std_23)
target_compile_definitions(frame_queue_release_test PRIVATE NDEBUG)
target_include_directories(frame_queue_release_test PRIVATE "${SHADGT_ROOT}/src")
if(MSVC)
    target_compile_options(frame_queue_release_test PRIVATE /EHsc)
endif()
add_test(NAME frame_queue_release COMMAND frame_queue_release_test
    "${CMAKE_CURRENT_BINARY_DIR}/frame-queue-release-disabled")

# Exercise the actual consumer under production Release preprocessing. The old
# body differs only by the missing policy condition and must fail these cases.
add_executable(compute_menu_policy_test compute_menu_policy_test.cpp)
target_compile_features(compute_menu_policy_test PRIVATE cxx_std_23)
target_compile_definitions(compute_menu_policy_test PRIVATE NDEBUG)
target_include_directories(compute_menu_policy_test PRIVATE "${SHADGT_ROOT}/src" "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(compute_menu_policy_test PRIVATE /EHsc)
endif()
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/compute_policy.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_compute_policy.py"
        "${SHADGT_ROOT}/src/video_core/renderer_vulkan/vk_rasterizer_ahead.cpp" "${CMAKE_CURRENT_BINARY_DIR}/compute_policy.inc"
    DEPENDS extract_compute_policy.py "${SHADGT_ROOT}/src/video_core/renderer_vulkan/vk_rasterizer_ahead.cpp" VERBATIM)
target_sources(compute_menu_policy_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/compute_policy.inc")
add_test(NAME compute_menu_policy_release COMMAND compute_menu_policy_test)
foreach(case IN ITEMS "--legacy-negative" "--legacy-negative-same" "--legacy-negative-null")
    string(REPLACE "--legacy-negative" "compute_menu_policy_old" test_name "${case}")
    add_test(NAME "${test_name}"
        COMMAND "${Python3_EXECUTABLE}" -c
            "import subprocess,sys; p=subprocess.run(sys.argv[1:]); sys.exit(0 if p.returncode==9 else 1)"
            "$<TARGET_FILE:compute_menu_policy_test>" "${case}")
endforeach()

# Source-extracted functions use the production diagnostic macro, including its
# NDEBUG branch, rather than a duplicated test-only definition.
set(NATIVE_DIAGNOSTIC_CONTEXT "${CMAKE_CURRENT_BINARY_DIR}/native-diagnostic-context.h")
add_custom_command(OUTPUT "${NATIVE_DIAGNOSTIC_CONTEXT}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract_native_diagnostic.py"
        "${NATIVE_RASTERIZER_ALL}"
        "${NATIVE_DIAGNOSTIC_CONTEXT}"
    DEPENDS extract_native_diagnostic.py
        "${NATIVE_RASTERIZER_ALL}"
    VERBATIM)
get_directory_property(NATIVE_TEST_TARGETS BUILDSYSTEM_TARGETS)
foreach(NATIVE_TEST_TARGET IN LISTS NATIVE_TEST_TARGETS)
    target_sources(${NATIVE_TEST_TARGET} PRIVATE "${NATIVE_DIAGNOSTIC_CONTEXT}")
    if(MSVC)
        target_compile_options(${NATIVE_TEST_TARGET} PRIVATE "/FI${NATIVE_DIAGNOSTIC_CONTEXT}")
    else()
        target_compile_options(${NATIVE_TEST_TARGET} PRIVATE -include "${NATIVE_DIAGNOSTIC_CONTEXT}")
    endif()
endforeach()

# Added after the loop above, which gives every target the diagnostic context: this one compiles nothing.
add_custom_target(native_rasterizer_all ALL DEPENDS "${NATIVE_RASTERIZER_ALL}")
