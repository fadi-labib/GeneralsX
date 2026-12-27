# GeneralsX @build dx8wasm - browser WebGL2 driver backed by the dx8wasm renderer (DX8WASM_DIR checkout).

# dx8wasm's sources are compiled straight into a static library: add_subdirectory would drag in its
# smoke-test executables and clash with the engine's own SDL3.
add_library(dx8wasm_backend STATIC
    ${DX8WASM_DIR}/runtime/d3d8webgl/d3d8.cpp
    ${DX8WASM_DIR}/runtime/d3d8webgl/device.cpp
    ${DX8WASM_DIR}/runtime/graphics-ff/ff_shader.cpp
    ${DX8WASM_DIR}/runtime/coverage/coverage.cpp
    ${DX8WASM_DIR}/runtime/telemetry/telemetry.cpp
    # On-demand OPFS archive reads: the blocking ranged-read primitive the engine thread calls.
    ${DX8WASM_DIR}/runtime/platform/opfs_bridge.cpp
    ${DX8WASM_DIR}/runtime/runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/DX8WasmPlatformSeam.cpp
)
target_compile_features(dx8wasm_backend PUBLIC cxx_std_17)
# dx8wasm's own d3d8.h stays private to it: the engine builds against the d3d8_headers target.
target_include_directories(dx8wasm_backend
    PUBLIC ${DX8WASM_DIR}/runtime/include
    PRIVATE ${DX8WASM_DIR}/runtime ${DX8WASM_DIR}/runtime/d3d8
)
target_link_libraries(dx8wasm_backend PRIVATE SDL3::SDL3)

target_sources(core_graphics_driver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Include/DX8WasmGraphicsDriver.h
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/DX8WasmGraphicsDriver.cpp
)
target_include_directories(core_graphics_driver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Include)
