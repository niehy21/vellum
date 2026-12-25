cmake_minimum_required(VERSION 3.23)

project(vellum
  VERSION 1.0.0
  DESCRIPTION "Modern C++20 open-source PDF infrastructure engine (zero PDF library dependencies)"
  LANGUAGES C CXX
)

# ------------------------------------------------------------------------------
# Global C++20 configuration
# ------------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ------------------------------------------------------------------------------
# Build options
# ------------------------------------------------------------------------------
option(VELLUM_BUILD_TOOLS "Build CLI tool (vellum)" ON)
option(VELLUM_BUILD_GUI "Build cross-platform Vellum Studio desktop GUI" ON)
option(VELLUM_BUILD_WASM "Build WebAssembly exports (native static wrapper without Emscripten)" OFF)
option(VELLUM_BUILD_DOCS "Build Doxygen HTML API documentation" OFF)
option(VELLUM_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(VELLUM_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(VELLUM_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(VELLUM_STATIC_RUNTIME "Statically link C/C++ runtime libraries for standalone portable binaries" OFF)
option(VELLUM_USE_ZLIB "Enable optional ZLIB FlateDecode plugin codec" OFF)

if(VELLUM_STATIC_RUNTIME AND MSVC AND NOT VELLUM_ENABLE_ASAN)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ------------------------------------------------------------------------------
# Common compiler warnings & sanitizers interface target
# ------------------------------------------------------------------------------
add_library(vellum_build_options INTERFACE)

if(MSVC)
  target_compile_options(vellum_build_options INTERFACE
    /W4
    $<$<COMPILE_LANGUAGE:CXX>:/permissive->
    $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
    /utf-8
    $<$<BOOL:${VELLUM_WARNINGS_AS_ERRORS}>:/WX>
  )
  if(VELLUM_ENABLE_ASAN)
    target_compile_options(vellum_build_options INTERFACE /fsanitize=address)
  endif()
else()
  target_compile_options(vellum_build_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    $<$<BOOL:${VELLUM_WARNINGS_AS_ERRORS}>:-Werror>
  )
  if(VELLUM_ENABLE_ASAN)
    target_compile_options(vellum_build_options INTERFACE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(vellum_build_options INTERFACE -fsanitize=address)
  endif()
  if(VELLUM_ENABLE_UBSAN)
    target_compile_options(vellum_build_options INTERFACE -fsanitize=undefined -fno-omit-frame-pointer)
    target_link_options(vellum_build_options INTERFACE -fsanitize=undefined)
  endif()
  if(VELLUM_STATIC_RUNTIME AND MINGW AND NOT VELLUM_ENABLE_ASAN)
    target_link_options(vellum_build_options INTERFACE -static)
  endif()
endif()

if(EMSCRIPTEN)
  # Permit throws from every layer to reach the C ABI exception handlers.
  target_compile_options(vellum_build_options INTERFACE $<$<COMPILE_LANGUAGE:CXX>:-fexceptions>)
  target_link_options(vellum_build_options INTERFACE -fexceptions)
endif()

# ------------------------------------------------------------------------------
# Optional general-purpose codecs (non-PDF permissive libraries only)
# ------------------------------------------------------------------------------
if(VELLUM_USE_ZLIB)
  find_package(ZLIB REQUIRED)
endif()

# ------------------------------------------------------------------------------
# Layer 1: vellum_cos_core
# Zero-copy binary reader, COS object model, lexer, parser, pluggable codecs
# ------------------------------------------------------------------------------
add_library(vellum_cos_core
  src/core/json.cpp
  src/core/standard14.cpp
  src/cos/object.cpp
  src/cos/lexer.cpp
  src/cos/parser.cpp
  src/cos/serializer.cpp
  src/codec/registry.cpp
  src/codec/builtin_codecs.cpp
  src/codec/predictor.cpp
  src/codec/flate_codec.cpp
  src/codec/lzw_codec.cpp
  src/codec/dct_codec.cpp
  src/codec/dct_encode.cpp
  src/codec/ccitt_codec.cpp
  src/codec/jbig2_codec.cpp
  src/codec/jbig2_bitmap.cpp
  src/codec/jbig2_entropy.cpp
  src/codec/jbig2_symbols.cpp
  src/codec/mq_decoder.cpp
  src/codec/jpx_codec.cpp
  src/codec/jpx_markers.cpp
  src/codec/jpx_packets.cpp
  src/codec/jpx_tier1.cpp
  src/codec/jpx_dwt.cpp
)
add_library(vellum::cos_core ALIAS vellum_cos_core)

target_include_directories(vellum_cos_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vellum_cos_core
  PRIVATE
    vellum_build_options
)
if(VELLUM_USE_ZLIB)
  target_compile_definitions(vellum_cos_core PUBLIC VELLUM_HAS_ZLIB=1)
  target_link_libraries(vellum_cos_core PRIVATE ZLIB::ZLIB)
endif()

# ------------------------------------------------------------------------------
# Layer 2: vellum_doc_model
# Document lifecycle, XRef / ObjStm, incremental save, encryption, page tree
# ------------------------------------------------------------------------------
add_library(vellum_doc_model
  # Shared content interpreter for image placement analysis and the rendering front end.
  src/content/content_stream.cpp
  src/content/graphics_state.cpp
  src/content/inline_image.cpp
  src/content/interpreter.cpp
  # PNG and JPEG import shared by page objects and stamp appearances.
  src/content/image_import.cpp
  # Shared Type 2 parser and interpreter for the subsetter and renderer.
  src/content/cff_font.cpp
  src/content/cff_type2.cpp
  src/content/sfnt_directory.cpp
  src/crypto/asn1.cpp
  src/crypto/ecdsa.cpp
  src/crypto/legacy_pbe.cpp
  src/crypto/pkcs12.cpp
  src/crypto/store.cpp
  src/crypto/primitives.cpp
  src/crypto/rsa.cpp
  src/doc/acroform.cpp
  src/doc/annotation_appearance.cpp
  src/doc/annotation_shapes.cpp
  src/doc/annotations.cpp
  src/doc/assembly.cpp
  src/doc/attachments.cpp
  src/doc/checker.cpp
  src/doc/cff_subset.cpp
  src/doc/cmap.cpp
  src/doc/certificate.cpp
  src/doc/cms.cpp
  src/doc/document.cpp
  src/doc/encoding.cpp
  src/doc/field_appearance.cpp
  src/doc/font_embed.cpp
  src/doc/json_codec.cpp
  src/doc/layers.cpp
  src/doc/linearization_graph.cpp
  src/doc/linearization_writer.cpp
  src/doc/linearize.cpp
  src/doc/object_crypto.cpp
  src/doc/optimizer.cpp
  src/doc/page_labels.cpp
  src/doc/pages.cpp
  src/doc/pdfa.cpp
  src/doc/pdfa_repair.cpp
  src/doc/pdfa_fonts.cpp
  src/doc/structure_tree.cpp
  src/doc/report_json.cpp
  src/doc/security.cpp
  src/doc/signature.cpp
  src/doc/stamping.cpp
  src/doc/system_fonts.cpp
  src/doc/truetype_subset.cpp
  src/doc/writer.cpp
  src/doc/xmp.cpp
  src/doc/xref.cpp
)
add_library(vellum::doc_model ALIAS vellum_doc_model)
if(WIN32)
  target_link_libraries(vellum_doc_model PRIVATE bcrypt crypt32 ncrypt advapi32)
endif()

target_link_libraries(vellum_doc_model
  PUBLIC
    vellum::cos_core
  PRIVATE
    vellum_build_options
)

# ------------------------------------------------------------------------------
# Layer 3: vellum_content_engine
# Font programs, text extraction, layout, page editing and redaction
# ------------------------------------------------------------------------------
add_library(vellum_content_engine
  src/content/extractor.cpp
  src/content/font.cpp
  src/content/layout.cpp
  src/content/ocr.cpp
  src/content/auto_tag.cpp
  src/content/page_editor.cpp
  src/content/paragraph_editor.cpp
  src/content/redactor.cpp
  src/content/truetype.cpp
  src/content/type1_font.cpp
)
add_library(vellum::content_engine ALIAS vellum_content_engine)

target_link_libraries(vellum_content_engine
  PUBLIC
    vellum::doc_model
  PRIVATE
    vellum_build_options
)

# ------------------------------------------------------------------------------
# Layer 4: device-independent paint commands, software rasterization, PNG and SVG
# ------------------------------------------------------------------------------
add_library(vellum_render
  src/render/calculator.cpp
  src/render/color.cpp
  src/render/diff.cpp
  src/render/display_list.cpp
  src/render/font_fallback.cpp
  src/render/icc_profile.cpp
  src/render/resource_cache.cpp
  src/render/image.cpp
  src/render/png_encoder.cpp
  src/render/raster_geometry.cpp
  src/render/raster_glyph.cpp
  src/render/raster_sampling.cpp
  src/render/raster_scan.cpp
  src/render/rasterizer.cpp
  src/render/shading.cpp
  src/render/svg_backend.cpp
)
add_library(vellum::render ALIAS vellum_render)

add_library(vellum_convert
  src/convert/import.cpp
  src/convert/import_markup.cpp
  src/convert/export.cpp
  src/convert/export_grid.cpp
  src/convert/export_ooxml.cpp
  src/convert/zip_writer.cpp
)
add_library(vellum::convert ALIAS vellum_convert)
target_link_libraries(vellum_convert PUBLIC vellum::render PRIVATE vellum_build_options)
if(NOT EMSCRIPTEN)
  find_package(Threads REQUIRED)
  target_link_libraries(vellum_render PUBLIC Threads::Threads)
endif()
target_link_libraries(vellum_render
  PUBLIC
    vellum::content_engine
  PRIVATE
    vellum_build_options
)

# ------------------------------------------------------------------------------
# C99 ABI. The shared library exports only the annotated C entry points.
# ------------------------------------------------------------------------------
function(vellum_c_library target kind)
  add_library(${target} ${kind} src/c/vellum_c.cpp)
  target_compile_definitions(${target} PRIVATE VELLUM_VERSION="${PROJECT_VERSION}")
  target_include_directories(${target} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  )
  target_link_libraries(${target} PRIVATE vellum::render vellum_build_options)
endfunction()

vellum_c_library(vellum_c_static STATIC)
add_library(vellum::c_static ALIAS vellum_c_static)
target_compile_definitions(vellum_c_static PUBLIC VELLUM_C_STATIC)

if(NOT EMSCRIPTEN)
  vellum_c_library(vellum_c SHARED)
  add_library(vellum::c ALIAS vellum_c)
  target_compile_definitions(vellum_c PRIVATE VELLUM_C_BUILD)
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
     AND "c++" IN_LIST CMAKE_CXX_IMPLICIT_LINK_LIBRARIES)
    # A standalone Clang driver targeting LLVM-MinGW otherwise looks for libgcc.
    target_link_options(vellum_c PRIVATE -rtlib=compiler-rt -unwindlib=libunwind)
    # ctypes uses the loaded DLL's directory, not PATH, to resolve dependencies.
    get_filename_component(compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(runtime_dlls)
    if(NOT VELLUM_STATIC_RUNTIME)
      list(APPEND runtime_dlls libc++.dll libunwind.dll)
    endif()
    if(VELLUM_ENABLE_ASAN)
      list(APPEND runtime_dlls "libclang_rt.asan_dynamic-${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}.dll")
    endif()
    foreach(dll IN LISTS runtime_dlls)
      unset(runtime_path)
      find_file(runtime_path "${dll}" HINTS "${CMAKE_SYSROOT}/bin" "${compiler_bin}" NO_CACHE)
      if(runtime_path)
        add_custom_command(TARGET vellum_c POST_BUILD
          COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${runtime_path}" "$<TARGET_FILE_DIR:vellum_c>"
          VERBATIM)
      endif()
    endforeach()
  endif()
  set_target_properties(vellum_c PROPERTIES
    VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  if(NOT WIN32 AND NOT BUILD_SHARED_LIBS)
    set_target_properties(vellum_render vellum_content_engine vellum_doc_model vellum_cos_core
      PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  endif()
endif()

if(EMSCRIPTEN OR VELLUM_BUILD_WASM)
  if(EMSCRIPTEN)
    add_executable(vellum_wasm bindings/wasm/vellum_wasm.cpp)
    set_target_properties(vellum_wasm PROPERTIES SUFFIX ".mjs")
    target_link_options(vellum_wasm PRIVATE
      --no-entry -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createVellum
      -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=4194304 -sENVIRONMENT=web,node
      -sEXPORTED_FUNCTIONS=_vellum_buffer_free,_vellum_error_free
      -sEXPORTED_RUNTIME_METHODS=HEAPU8,UTF8ToString
    )
  else()
    add_library(vellum_wasm STATIC bindings/wasm/vellum_wasm.cpp)
  endif()
  target_include_directories(vellum_wasm PUBLIC bindings/wasm)
  target_link_libraries(vellum_wasm PUBLIC vellum::c_static PRIVATE vellum_build_options)
endif()

# ------------------------------------------------------------------------------
# Shared by the user interfaces only. The PDF layers have no locale dependencies.
# ------------------------------------------------------------------------------
add_library(vellum_i18n STATIC EXCLUDE_FROM_ALL src/i18n/i18n.cpp)
add_library(vellum::i18n ALIAS vellum_i18n)
target_include_directories(vellum_i18n PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(vellum_i18n PRIVATE vellum_build_options)

# ------------------------------------------------------------------------------
# CLI Tool
# ------------------------------------------------------------------------------
if(VELLUM_BUILD_TOOLS)
  add_executable(vellum tools/vellum/main.cpp)
  target_compile_definitions(vellum PRIVATE VELLUM_VERSION="${PROJECT_VERSION}")
  target_link_libraries(vellum PRIVATE vellum::convert vellum::i18n vellum_build_options)
  if(MINGW)
    target_link_options(vellum PRIVATE -municode)
  endif()
endif()

# ------------------------------------------------------------------------------
# Vellum Studio. Only the desktop shell needs a window system or OpenGL.
# ------------------------------------------------------------------------------
if(VELLUM_BUILD_GUI)
  add_library(vellum_studio_model STATIC
    tools/vellum_studio/app/preferences.cpp
    tools/vellum_studio/model/page_layout.cpp
    tools/vellum_studio/model/ocr_bridge.cpp
    tools/vellum_studio/model/studio_controller.cpp
    tools/vellum_studio/model/studio_editor.cpp
    tools/vellum_studio/model/studio_render_worker.cpp
  )
  target_include_directories(vellum_studio_model PUBLIC tools/vellum_studio/model)
  target_link_libraries(vellum_studio_model PUBLIC vellum::convert vellum::i18n PRIVATE vellum_build_options)

  include(FetchContent)
  set(GLFW_BUILD_DOCS OFF)
  set(GLFW_BUILD_TESTS OFF)
  set(GLFW_BUILD_EXAMPLES OFF)
  set(GLFW_INSTALL OFF)
  FetchContent_Declare(glfw
    URL https://github.com/glfw/glfw/archive/refs/tags/3.4.zip
    URL_HASH SHA256=a133ddc3d3c66143eba9035621db8e0bcf34dba1ee9514a9e23e96afd39fd57a
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.zip
    URL_HASH SHA256=46995be2b3185c6132491673635945b0b18b22a4d28f31ef0e6f331ac165a267
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_MakeAvailable(glfw imgui)

  add_library(vellum_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
  )
  target_include_directories(vellum_imgui SYSTEM PUBLIC
    ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${glfw_SOURCE_DIR}/include
  )
  target_link_libraries(vellum_imgui PRIVATE glfw ${CMAKE_DL_LIBS})
  if(MSVC)
    target_compile_options(vellum_imgui PRIVATE /W0)
  else()
    target_compile_options(vellum_imgui PRIVATE -w)
  endif()

  add_library(vellum_studio_ui STATIC
    tools/vellum_studio/app/document_tools.cpp
    tools/vellum_studio/app/conversions.cpp
    tools/vellum_studio/app/file_dialog.cpp
    tools/vellum_studio/app/editor.cpp
    tools/vellum_studio/app/edit_panel.cpp
    tools/vellum_studio/app/placement.cpp
    tools/vellum_studio/app/review_overlay.cpp
    tools/vellum_studio/app/print.cpp
    tools/vellum_studio/app/signatures.cpp
    tools/vellum_studio/app/workspace.cpp
    tools/vellum_studio/app/texture.cpp
    tools/vellum_studio/app/window_chrome.cpp
    tools/vellum_studio/app/studio_ui.cpp
    tools/vellum_studio/app/viewport.cpp
    tools/vellum_studio/app/inspector.cpp
  )
  target_compile_definitions(vellum_studio_ui PUBLIC VELLUM_VERSION="${PROJECT_VERSION}")
  target_link_libraries(vellum_studio_ui PUBLIC
    vellum_studio_model vellum::i18n vellum_imgui glfw vellum_build_options
  )
  add_executable(vellum-studio tools/vellum_studio/app/main.cpp)
  target_link_libraries(vellum-studio PRIVATE vellum_studio_ui)
  if(WIN32)
    target_sources(vellum-studio PRIVATE tools/vellum_studio/app/vellum_studio.rc)
    set_target_properties(vellum-studio PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_libraries(vellum_studio_ui PUBLIC opengl32 comdlg32 gdi32 dwmapi shell32)
    if(MINGW)
      target_link_options(vellum-studio PRIVATE -municode)
    elseif(MSVC)
      target_link_options(vellum-studio PRIVATE /ENTRY:wWinMainCRTStartup)
    endif()

    add_executable(vellum-uninstall WIN32
      packaging/windows/uninstall.cpp
      packaging/windows/uninstall.rc
    )
    set_target_properties(vellum-uninstall PROPERTIES OUTPUT_NAME "uninstall")
    target_link_libraries(vellum-uninstall PRIVATE msi shell32 user32 vellum_build_options)
    if(MINGW)
      target_link_options(vellum-uninstall PRIVATE -municode)
    elseif(MSVC)
      target_link_options(vellum-uninstall PRIVATE /ENTRY:wWinMainCRTStartup)
    endif()

    find_program(WIX_EXECUTABLE wix)
    if(WIX_EXECUTABLE AND VELLUM_BUILD_TOOLS)
      set(VELLUM_MSI_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/Vellum-Studio-${PROJECT_VERSION}-x64.msi")
      add_custom_target(vellum-msi
        COMMAND "${WIX_EXECUTABLE}" build
          -arch x64
          -ext WixToolset.UI.wixext
          -d "Version=${PROJECT_VERSION}"
          -d "SourceDir=${CMAKE_CURRENT_SOURCE_DIR}"
          -d "BinDir=$<TARGET_FILE_DIR:vellum-studio>"
          -o "${VELLUM_MSI_OUTPUT}"
          "${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/vellum.wxs"
        DEPENDS vellum-studio vellum vellum_c vellum-uninstall
        COMMENT "Building Windows MSI installer (${VELLUM_MSI_OUTPUT})"
        VERBATIM
      )
    endif()
  else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(vellum_studio_ui PUBLIC OpenGL::GL)
    if(APPLE)
      target_link_libraries(vellum_studio_ui PUBLIC "-framework Cocoa")
    endif()
  endif()
endif()

# ------------------------------------------------------------------------------
# API Documentation (Doxygen)
# ------------------------------------------------------------------------------
if(VELLUM_BUILD_DOCS)
  find_package(Doxygen REQUIRED)
  add_custom_target(vellum_docs
    COMMAND "${DOXYGEN_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Doxyfile"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    COMMENT "Generating Vellum Doxygen HTML documentation"
    VERBATIM
  )
endif()
