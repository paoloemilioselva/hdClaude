# ---------------------------------------------------------------------------
# hdClaude
#
# The Hydra render delegate. This is the only library in the project that
# includes both `pxr` headers and hdClaude's GPU layer, which is the point: it
# is the seam between OpenUSD and the renderer, and everything below it is
# testable without a USD runtime (docs/architecture.md 3).
#
# Built as a MODULE, not a SHARED library. Nothing links against a Hydra
# plugin; it is discovered and dlopened by the Plug system, and declaring it a
# module keeps CMake from generating an import library nothing would use.
# ---------------------------------------------------------------------------

add_library(hdClaude MODULE
    camera.cpp
    cull_volume.cpp
    dds_image.cpp
    exr_image.cpp
    png_image.cpp
    instancer.cpp
    light.cpp
    implicit_surface_scene_index_plugin.cpp
    light_linking_scene_index_plugin.cpp
    material.cpp
    material_compiler.cpp
    basis_curves.cpp
    mesh.cpp
    motion.cpp
    nurbs_scene_index_plugin.cpp
    particle_field.cpp
    primvars.cpp
    ray_visibility.cpp
    retessellation_scene_index_plugin.cpp
    sphere_scene_index.cpp
    render_buffer.cpp
    render_delegate.cpp
    render_pass.cpp
    render_settings.cpp
    render_settings_scene_index_plugin.cpp
    renderer_plugin.cpp
    scene_store.cpp
    refinement_queue.cpp
    subdivision.cpp
    texture_loader.cpp
    velocity_motion_scene_index_plugin.cpp
)

target_include_directories(hdClaude PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(hdClaude
    PRIVATE
        hdClaudeProjectOptions
        hdClaude::Core
        hdClaude::Gpu
        hdClaude::MaterialX
        hdClaude::Denoise
        hdClaudeBcdec
        hdClaudeStbPng
        ar
        hd
        hdsi
        hdMtlx
        hf
        hio
        plug
        pxOsd
        sdf
        tf
        trace
        usd
        usdLux
        vt
        work
)

target_compile_definitions(hdClaude PRIVATE HDCLAUDE_EXPORTS)

# OpenEXR, when the OpenUSD or Houdini found has it (cmake/OpenUSD.cmake,
# cmake/HoudiniUSD.cmake): an OpenEXR file under an extension no image plugin
# claims is then read rather than reported (exr_image.h).
if(TARGET hdClaudeOpenEXRCore)
  target_link_libraries(hdClaude PRIVATE hdClaudeOpenEXRCore)
  target_compile_definitions(hdClaude PRIVATE HDCLAUDE_HAS_OPENEXR)
endif()

# OpenUSD's headers are not warning-clean at /W4, and hdClaude's own warnings
# are the ones worth reading. This narrows the noise without lowering the bar
# for our own code, which is compiled with the same options everywhere else.
if(MSVC)
  target_compile_options(hdClaude PRIVATE /wd4244 /wd4267 /wd4275 /wd4251)
endif()

# The plugin's own name, with no lib prefix: Plug matches the LibraryPath in
# plugInfo.json literally, so a "libhdClaude.so" would simply not be found.
set_target_properties(hdClaude PROPERTIES
    PREFIX ""
    OUTPUT_NAME "hdClaude"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugin/usd"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugin/usd"
)
foreach(_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${_config}" _configUpper)
  set_target_properties(hdClaude PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${_configUpper} "${CMAKE_BINARY_DIR}/plugin/usd"
      RUNTIME_OUTPUT_DIRECTORY_${_configUpper} "${CMAKE_BINARY_DIR}/plugin/usd"
  )
endforeach()

# ---------------------------------------------------------------------------
# Plugin layout.
#
# Plug reads plugInfo.json from each PXR_PLUGINPATH_NAME entry and does not
# scan below it, so plugin/usd carries one whose Includes reaches the plugin's
# own, exactly as OpenUSD's plugin/usd does. Plug resolves LibraryPath relative
# to Root -- which the plugin's plugInfo.json sets to "..",
# the directory *above* the plugin's own. So the library sits beside the
# resource directory, not inside it, exactly as hdEmbree and hdStorm do:
#
#   plugin/usd/plugInfo.json  {"Includes": ["*/resources/"]}
#   plugin/usd/hdClaude.dll  (hdClaude.so on Linux)
#   plugin/usd/hdClaude/resources/plugInfo.json
#   plugin/usd/hdClaude/resources/shaders/*.glsl
#   plugin/usd/hdClaude/resources/mtlx/...
#
# Assembled at build time as well as at install, so the plugin is usable
# straight from the build tree -- which is how it is actually tested.
# ---------------------------------------------------------------------------
set(HDCLAUDE_PLUGIN_RESOURCES "${CMAKE_BINARY_DIR}/plugin/usd/hdClaude/resources")

# LibraryPath must name the module exactly as the linker wrote it -- hdClaude.dll
# on Windows, hdClaude.so on Linux -- so it is generated from the target rather
# than written by hand. A hard-coded name loads on one platform and is silently
# not found on the other.
file(GENERATE
    OUTPUT "${HDCLAUDE_PLUGIN_RESOURCES}/plugInfo.json"
    INPUT  "${CMAKE_SOURCE_DIR}/resources/plugInfo.json.in")
file(GENERATE
    OUTPUT "${CMAKE_BINARY_DIR}/plugin/usd/plugInfo.json"
    CONTENT "{\n    \"Includes\": [ \"*/resources/\" ]\n}\n")

# A target of its own that runs on every build, not a POST_BUILD step of the
# library. The kernels are read at run time, so a change to a .glsl file
# relinks nothing, and a step attached to the link never ran for one: the
# build-tree plugin kept the previous kernels, and the USD tests -- which load
# the build tree -- tested those while the install had the new ones
# (docs/implementation-notes.md, 2026-11-11). Copying a few dozen files on
# every build is cheaper than finding that out again.
add_custom_target(hdClaudePluginResources ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/shaders"
            "${HDCLAUDE_PLUGIN_RESOURCES}/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/mtlx"
            "${HDCLAUDE_PLUGIN_RESOURCES}/mtlx"
    COMMENT "hdClaude: assembling the plugin tree in ${CMAKE_BINARY_DIR}/plugin/usd"
    VERBATIM
)
add_dependencies(hdClaude hdClaudePluginResources)

set(_plugins "${HDCLAUDE_PLUGIN_INSTALL_DIR}")
install(TARGETS hdClaude
    LIBRARY DESTINATION "${_plugins}"
    RUNTIME DESTINATION "${_plugins}"
)
install(FILES "${HDCLAUDE_PLUGIN_RESOURCES}/plugInfo.json"
    DESTINATION "${_plugins}/hdClaude/resources")
install(FILES "${CMAKE_BINARY_DIR}/plugin/usd/plugInfo.json"
    DESTINATION "${_plugins}")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/shaders/"
    DESTINATION "${_plugins}/hdClaude/resources/shaders")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/mtlx/"
    DESTINATION "${_plugins}/hdClaude/resources/mtlx")

# The usdview plugin: hdClaude > Render Stats, a live panel of the delegate's
# render stats (docs/render-stats.md). Python, found through the plugin path
# like the delegate and imported from lib/python, which setup_usd_env puts on
# PYTHONPATH. Not for Houdini, whose viewport has a stats panel of its own.
if(NOT HDCLAUDE_HOUDINI_VERSION)
  install(FILES "${CMAKE_SOURCE_DIR}/resources/usdview/plugInfo.json"
      DESTINATION "${_plugins}/hdClaudeUsdview/resources")
  install(DIRECTORY "${CMAKE_SOURCE_DIR}/resources/usdview/hdClaudeUsdview"
      DESTINATION "lib/python"
      PATTERN "__pycache__" EXCLUDE)
endif()

# The Open Image Denoise runtime, beside the plugin in hdClaude/oidn, where the
# delegate looks for it (docs/denoising.md 2) -- in the build tree, for the
# tests, and in the install, for usdview and the rez package. Not for Houdini,
# which ships OIDN and loads it into the same process: a second copy of a
# library of that name is the crash cmake/OpenImageDenoise.cmake describes.
if(HDCLAUDE_ENABLE_OIDN AND HDCLAUDE_OIDN_AVAILABLE AND NOT HDCLAUDE_HOUDINI_VERSION)
  set(_oidn_tree "${CMAKE_BINARY_DIR}/plugin/usd/hdClaude/oidn")
  add_custom_target(hdClaudeOidnRuntime ALL
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_oidn_tree}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              ${HDCLAUDE_OIDN_RUNTIME} ${HDCLAUDE_OIDN_LICENCES} "${_oidn_tree}"
      COMMENT "hdClaude: copying Open Image Denoise ${HDCLAUDE_OIDN_VERSION} into the plugin tree"
      VERBATIM)
  add_dependencies(hdClaude hdClaudeOidnRuntime)
  # Symbolic links as links: the Linux package's sonames point at the
  # versioned files, and the loader asks for the soname.
  install(FILES ${HDCLAUDE_OIDN_RUNTIME} ${HDCLAUDE_OIDN_LICENCES}
      DESTINATION "${_plugins}/hdClaude/oidn")
endif()

# ---------------------------------------------------------------------------
# Houdini.
#
# A package in the user preferences puts the install prefix on HOUDINI_PATH,
# which puts its dso/usd_plugins on the USD plugin path; UsdRenderers.json,
# at the prefix's root, is what Solaris reads to offer the delegate in its
# viewport menu and to know what it renders.
# ---------------------------------------------------------------------------
if(HDCLAUDE_HOUDINI_VERSION)
  # Where the package finds the plugin. scripts/package_houdini.py writes the
  # zip's package from the same template with $HOUDINI_USER_PREF_DIR/hdClaude.
  set(HDCLAUDE_PACKAGE_ROOT "${CMAKE_INSTALL_PREFIX}")
  configure_file("${CMAKE_SOURCE_DIR}/resources/houdini/hdClaude.json.in"
                 "${CMAKE_BINARY_DIR}/houdini/hdClaude.json" @ONLY)
  install(FILES "${CMAKE_SOURCE_DIR}/resources/houdini/UsdRenderers.json"
      DESTINATION ".")
  # The delegate's settings as Houdini parameters: the viewport's Display
  # Options and the Render Settings LOP. Generated, and checked by the
  # usd_houdini_parameters test (scripts/generate_houdini_parameters.py).
  install(DIRECTORY "${CMAKE_SOURCE_DIR}/resources/houdini/soho"
      DESTINATION ".")
  # The delegate's page in the Render Stats panel, which UsdRenderers.json
  # names relative to itself (docs/render-stats.md).
  install(DIRECTORY "${CMAKE_SOURCE_DIR}/resources/houdini/renderstats"
      DESTINATION ".")
  # A component of its own, because it is the one file installed outside the
  # prefix: scripts/package_houdini.py stages the rest without touching this
  # machine's preferences, and writes a package of its own for the zip.
  install(FILES "${CMAKE_BINARY_DIR}/houdini/hdClaude.json"
      DESTINATION "${HDCLAUDE_HOUDINI_USER_PREF_DIR}/packages"
      COMPONENT HoudiniUserPackage)
endif()
