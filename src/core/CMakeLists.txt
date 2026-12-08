# ---------------------------------------------------------------------------
# hdClaudeCore
#
# No Vulkan, no OpenUSD, no third-party dependency. This is deliberate: the
# colour pipeline, the spectral sensor, hashing, and the shader cache are the
# parts most worth testing exhaustively, and they are testable on any host with
# a compiler. The core-only preset exists to run those tests.
# ---------------------------------------------------------------------------

add_library(hdClaudeCore STATIC
    color_space.cpp
    curve_sweep.cpp
    display.cpp
    gaussian_splats.cpp
    hash.cpp
    image_metrics.cpp
    quad_tessellation.cpp
    ray_visibility.cpp
    shader_cache.cpp
    sphere_mesh.cpp
    photometry.cpp
    spectrum.cpp
    tessellation.cpp
    texture_compression.cpp
)

add_library(hdClaude::Core ALIAS hdClaudeCore)

target_include_directories(hdClaudeCore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# The chromaticity table's faces are fitted on threads (spectrum.cpp); on Linux
# std::thread needs the platform's thread library linked.
find_package(Threads REQUIRED)
target_link_libraries(hdClaudeCore PUBLIC hdClaudeProjectOptions Threads::Threads)

set_target_properties(hdClaudeCore PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
