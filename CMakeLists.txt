cmake_minimum_required(VERSION 3.16)
project(vulkan-engine LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Vulkan REQUIRED)
find_package(glfw3 3.3 REQUIRED)
find_package(glm REQUIRED)

# Pull in VMA
add_subdirectory(third_party/vma)

if (DEFINED Vulkan_GLSLC_EXECUTABLE AND EXISTS "${Vulkan_GLSLC_EXECUTABLE}")
    set(GLSLC_EXECUTABLE "${Vulkan_GLSLC_EXECUTABLE}")
else()
    find_program(GLSLC_EXECUTABLE
        NAMES glslc
        HINTS
            "$ENV{VULKAN_SDK}/Bin"
            "$ENV{VULKAN_SDK}/bin")
endif()

if (NOT GLSLC_EXECUTABLE)
    message(FATAL_ERROR "glslc was not found. Install the Vulkan SDK or add glslc to PATH.")
endif()

set(VKENG_SHADER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
set(VKENG_ASSET_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/assets")
file(MAKE_DIRECTORY "${VKENG_SHADER_OUTPUT_DIR}")
file(MAKE_DIRECTORY "${VKENG_ASSET_OUTPUT_DIR}")

# Extra arguments after output_file are files the shader #includes, so that
# editing one of them recompiles the shader.
function(vkeng_compile_shader source_file output_file)
    add_custom_command(
        OUTPUT "${output_file}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${VKENG_SHADER_OUTPUT_DIR}"
        COMMAND "${GLSLC_EXECUTABLE}" "${source_file}" -o "${output_file}"
        DEPENDS "${source_file}" ${ARGN}
        COMMENT "Compiling shader ${source_file}"
        VERBATIM)
endfunction()

function(vkeng_stage_runtime_file source_file relative_output_path staged_files_var)
    set(output_file "${VKENG_ASSET_OUTPUT_DIR}/${relative_output_path}")
    get_filename_component(output_dir "${output_file}" DIRECTORY)

    add_custom_command(
        OUTPUT "${output_file}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${output_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${source_file}" "${output_file}"
        DEPENDS "${source_file}"
        COMMENT "Staging asset ${relative_output_path}"
        VERBATIM)

    set(${staged_files_var} ${${staged_files_var}} "${output_file}" PARENT_SCOPE)
endfunction()

vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/shader.vert" "${VKENG_SHADER_OUTPUT_DIR}/vert.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/shader.frag" "${VKENG_SHADER_OUTPUT_DIR}/frag.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/shadow.vert" "${VKENG_SHADER_OUTPUT_DIR}/shadow_vert.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/shadow.frag" "${VKENG_SHADER_OUTPUT_DIR}/shadow_frag.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/fullscreen.vert" "${VKENG_SHADER_OUTPUT_DIR}/fullscreen_vert.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/bloom_down.frag" "${VKENG_SHADER_OUTPUT_DIR}/bloom_down_frag.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/bloom_up.frag" "${VKENG_SHADER_OUTPUT_DIR}/bloom_up_frag.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/composite.frag" "${VKENG_SHADER_OUTPUT_DIR}/composite_frag.spv")
set(VKENG_IBL_COMMON "${CMAKE_CURRENT_SOURCE_DIR}/shaders/ibl_common.glsl")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/ibl_source.comp" "${VKENG_SHADER_OUTPUT_DIR}/ibl_source_comp.spv" "${VKENG_IBL_COMMON}")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/ibl_irradiance.comp" "${VKENG_SHADER_OUTPUT_DIR}/ibl_irradiance_comp.spv" "${VKENG_IBL_COMMON}")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/ibl_prefilter.comp" "${VKENG_SHADER_OUTPUT_DIR}/ibl_prefilter_comp.spv" "${VKENG_IBL_COMMON}")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/ibl_brdf_lut.comp" "${VKENG_SHADER_OUTPUT_DIR}/ibl_brdf_lut_comp.spv" "${VKENG_IBL_COMMON}")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/skybox.vert" "${VKENG_SHADER_OUTPUT_DIR}/skybox_vert.spv")
vkeng_compile_shader("${CMAKE_CURRENT_SOURCE_DIR}/shaders/skybox.frag" "${VKENG_SHADER_OUTPUT_DIR}/skybox_frag.spv")

add_custom_target(compile_shaders
    DEPENDS
        "${VKENG_SHADER_OUTPUT_DIR}/vert.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/frag.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/shadow_vert.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/shadow_frag.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/fullscreen_vert.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/bloom_down_frag.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/bloom_up_frag.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/composite_frag.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/ibl_source_comp.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/ibl_irradiance_comp.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/ibl_prefilter_comp.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/ibl_brdf_lut_comp.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/skybox_vert.spv"
        "${VKENG_SHADER_OUTPUT_DIR}/skybox_frag.spv")

file(GLOB_RECURSE VKENG_ASSET_SOURCES
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES false
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/assets"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/*")

set(VKENG_STAGED_ASSET_FILES)
foreach(asset_relative_path IN LISTS VKENG_ASSET_SOURCES)
    vkeng_stage_runtime_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/${asset_relative_path}"
        "${asset_relative_path}"
        VKENG_STAGED_ASSET_FILES)
endforeach()

add_custom_target(stage_assets DEPENDS ${VKENG_STAGED_ASSET_FILES})

add_custom_target(prepare_runtime_content
    DEPENDS
        compile_shaders
        stage_assets)

# ============================================================================
# Engine static library — compiled once, linked by all executables
# ============================================================================

add_library(vulkan-engine STATIC
    # Components
    src/components/Light.cpp
    src/components/MeshRenderer.cpp
    # Core
    src/core/Buffer.cpp
    src/core/Engine.cpp
    src/core/EventSystem.cpp
    src/core/GlfwWindow.cpp
    src/core/InputManager.cpp
    src/core/Logger.cpp
    src/core/MemoryManager.cpp
    src/core/Result.cpp
    src/core/RuntimePaths.cpp
    src/core/Time.cpp
    src/core/VmaImplementation.cpp
    src/core/VulkanDevice.cpp
    src/core/VulkanInstance.cpp
    src/core/VulkanSwapChain.cpp
    # Math
    src/math/Transform.cpp
    # Rendering
    src/rendering/Camera.cpp
    src/rendering/CommandBuffer.cpp
    src/rendering/CommandPool.cpp
    src/rendering/DescriptorSet.cpp
    src/rendering/FirstPersonCameraController.cpp
    src/rendering/OrbitCameraController.cpp
    src/rendering/Pipeline.cpp
    src/rendering/PipelineManager.cpp
    src/rendering/RenderPass.cpp
    src/rendering/PostProcess.cpp
    src/rendering/Environment.cpp
    src/rendering/Renderer.cpp
    src/rendering/ShadowPass.cpp
    src/rendering/Vertex.cpp
    # Resources
    src/resources/GltfDocument.cpp
    src/resources/Json.cpp
    src/resources/Material.cpp
    src/resources/Mesh.cpp
    src/resources/MeshLoader.cpp
    src/resources/PrimitiveFactory.cpp
    src/resources/ResourceManager.cpp
    src/resources/Texture.cpp
    src/resources/TextureLoader.cpp
    # Scene
    src/scene/GltfSceneLoader.cpp
    src/scene/RdSceneLoader.cpp
    src/scene/SceneNode.cpp
)

target_include_directories(vulkan-engine
    PUBLIC  include
    PRIVATE third_party/include
)

target_compile_definitions(vulkan-engine
    PUBLIC
        GLM_ENABLE_EXPERIMENTAL
    PRIVATE
        VKENG_SHADER_OUTPUT_DIR=\"${VKENG_SHADER_OUTPUT_DIR}\"
        VKENG_ASSET_OUTPUT_DIR=\"${VKENG_ASSET_OUTPUT_DIR}\"
)

target_link_libraries(vulkan-engine
    PUBLIC
        Vulkan::Vulkan
        glfw
        glm::glm
        VulkanMemoryAllocator
)

# ============================================================================
# Application executables
# ============================================================================

add_executable(test_scene
    src/main.cpp
    src/TestSceneApp.cpp
)

add_executable(model_viewer
    src/model_viewer_main.cpp
    src/ModelViewerApp.cpp
)

add_executable(rd_viewer
    src/rd_viewer_main.cpp
    src/RdViewerApp.cpp
)

foreach(vkeng_app IN ITEMS test_scene model_viewer rd_viewer)
    add_dependencies(${vkeng_app} prepare_runtime_content)

    target_include_directories(${vkeng_app}
        PRIVATE third_party/include
    )

    target_link_libraries(${vkeng_app}
        PRIVATE
            vulkan-engine
    )
endforeach()

# ============================================================================
# Render regression tests: ctest --test-dir build -C Debug
# ============================================================================

enable_testing()

add_executable(compare_ppm tests/compare_ppm.cpp)

# Unit tests: plain executables that return the number of failed checks.
add_executable(json_tests tests/json_tests.cpp)
target_link_libraries(json_tests PRIVATE vulkan-engine)
add_test(NAME unit_json COMMAND json_tests)
add_executable(gltf_tests tests/gltf_tests.cpp)
target_link_libraries(gltf_tests PRIVATE vulkan-engine)
add_test(NAME unit_gltf COMMAND gltf_tests)

# Differential test: our glTF parser against cgltf (used only here, never in the renderer).
add_executable(gltf_oracle_test tests/gltf_oracle_test.cpp)
target_include_directories(gltf_oracle_test PRIVATE third_party/include)
target_link_libraries(gltf_oracle_test PRIVATE vulkan-engine)
add_test(NAME unit_gltf_oracle COMMAND gltf_oracle_test
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/gltf/test_scene.gltf"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/gltf/test_scene.glb"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/gltf/test_scene_embedded.gltf")

# Extra arguments after `frame` are passed to the viewer (e.g. --checker-floor).
# They travel to the script joined with "|", since -D values cannot hold a list.
function(vkeng_add_render_test test_name viewer scene_file frame)
    string(REPLACE ";" "|" extra_args "${ARGN}")
    add_test(NAME render_${test_name}
        COMMAND "${CMAKE_COMMAND}"
            "-DVIEWER=$<TARGET_FILE:${viewer}>"
            "-DCOMPARE_PPM=$<TARGET_FILE:compare_ppm>"
            "-DSCENE=${CMAKE_CURRENT_SOURCE_DIR}/assets/${scene_file}"
            "-DFRAME=${frame}"
            "-DEXTRA_ARGS=${extra_args}"
            "-DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/${test_name}.ppm"
            "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/test_output/$<CONFIG>/${test_name}.ppm"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/render_test.cmake")
    # Each test opens a window on the same GPU, so they must not run in parallel.
    set_tests_properties(render_${test_name} PROPERTIES RESOURCE_LOCK gpu_window TIMEOUT 120)
endfunction()

vkeng_add_render_test(coverage rd_viewer rd/coverage.rd 0)
vkeng_add_render_test(superquadrics rd_viewer rd/superquadrics.rd 0)
vkeng_add_render_test(terrain rd_viewer rd/t7d2_4s123.rd 0)
vkeng_add_render_test(neutron_static rd_viewer rd/neutron_static.rd 0)
vkeng_add_render_test(neutron_dynamic rd_viewer rd/neutron_dynamic.rd 20)
vkeng_add_render_test(transparency rd_viewer rd/transparency.rd 0)
vkeng_add_render_test(shadows rd_viewer rd/shadows.rd 0)
vkeng_add_render_test(model_viewer model_viewer cube.obj "")
# Texture filtering: mipmaps and anisotropic filtering on a grazing checker floor
vkeng_add_render_test(texture_filtering model_viewer cube.obj "" --checker-floor)
# Cook-Torrance PBR: gold spheres, roughness 0.1-1.0 across, metallic 1 (top) and 0 (bottom)
vkeng_add_render_test(material_grid model_viewer cube.obj "" --material-grid)
# glTF: the generated test scene (tools/make_gltf_test_asset.py), loaded from the .glb
vkeng_add_render_test(gltf_scene model_viewer gltf/test_scene.glb "")
# MSAA off: keeps the single-sample scene pass covered. Lines, points and
# wireframe make coverage.rd the scene where MSAA changes the most.
vkeng_add_render_test(coverage_no_msaa rd_viewer rd/coverage.rd 0 --msaa 1)
# Image-based lighting: the material grid under the procedural test sky, with
# the skybox. The sky is lopsided on purpose (warmer toward +X, a checker
# ground, one sun), so a flipped or rotated cube face changes the image. The
# camera looks up from the side: seen head-on its view rotation is the
# identity, which hides a skybox rotated the wrong way (R and R^T are equal).
vkeng_add_render_test(ibl model_viewer cube.obj "" --material-grid --env sky --view 60 -15)

# White furnace: white spheres in a uniform environment, with no lights, must
# reflect what an independent integration of the BRDF says they reflect
# (tools/furnace_check.py). This checks image-based lighting for correctness,
# where a golden only checks for change. Needs Python 3; skipped without it.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME ibl_furnace
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/furnace_check.py"
            --viewer "$<TARGET_FILE:model_viewer>"
            --scene "${CMAKE_CURRENT_SOURCE_DIR}/assets/cube.obj"
            --out-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/$<CONFIG>")
    set_tests_properties(ibl_furnace PROPERTIES RESOURCE_LOCK gpu_window TIMEOUT 120)

    # Equirect .hdr loading: the procedural sky written to a file
    # (tools/equirect_check.py) must render like the sky computed directly.
    # Catches orientation mistakes in the file convention that a golden made
    # from a downloaded .hdr would just record.
    add_test(NAME ibl_equirect
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/equirect_check.py"
            --viewer "$<TARGET_FILE:model_viewer>"
            --scene "${CMAKE_CURRENT_SOURCE_DIR}/assets/cube.obj"
            --out-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/$<CONFIG>")
    set_tests_properties(ibl_equirect PROPERTIES RESOURCE_LOCK gpu_window TIMEOUT 120)
else()
    message(STATUS "Python 3 not found: the ibl_furnace and ibl_equirect tests are skipped")
endif()
