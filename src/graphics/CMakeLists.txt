if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(lt_graphics LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    enable_testing()
endif()

if(NOT TARGET lt_loader)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../loader ${CMAKE_CURRENT_BINARY_DIR}/loader)
endif()

# El lado gráfico: los objetos que el juego recibe al pedir el dispositivo de la consola.
add_library(lt_graphics STATIC
    include/lt/graphics/graphics.h
    src/device.cpp
    src/device.h
    src/descriptor.cpp
    src/descriptor.h
    src/display.cpp
    src/display.h
    src/fence.cpp
    src/fidelityfx.cpp
    src/fidelityfx.h
    src/host/blake3.cpp
    src/host/blake3.h
    src/host/compose.cpp
    src/host/draw.cpp
    src/host/host.cpp
    src/host/host.h
    src/host/state.h
    src/host/title_root.h
    src/host/memory.cpp
    src/host/memory.h
    src/host/samplers.cpp
    src/host/samplers.h
    src/host/pipelines.cpp
    src/host/pipelines.h
    src/host/rectangles.cpp
    src/host/shaders.cpp
    src/host/shaders.h
    src/fence.h
    src/frame.cpp
    src/frame.h
    include/lt/graphics/capture.h
    src/capture.cpp
    src/list.cpp
    src/list.h
    src/list_state.cpp
    src/object.cpp
    src/object.h
    src/texture_layout.cpp
    src/texture_layout.h
    src/xg.cpp
    src/xg.h
    src/queue.cpp
    src/queue.h
    src/pipeline.cpp
    src/pipeline.h
    src/resource_types.h
    src/root.cpp
    src/root.h
    src/resource.cpp
    src/resource.h)
target_link_libraries(lt_graphics PRIVATE synchronization d3d12 dxgi d3dcompiler)

target_include_directories(lt_graphics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(lt_graphics PUBLIC lt_loader)
target_compile_features(lt_graphics PUBLIC cxx_std_20)
target_compile_definitions(lt_graphics PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_graphics PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(lt_graphics_tests
    tests/graphics_tests.cpp)
target_link_libraries(lt_graphics_tests PRIVATE lt_graphics)
target_include_directories(lt_graphics_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests)
target_compile_definitions(lt_graphics_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_graphics_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_graphics_tests COMMAND lt_graphics_tests)
set_tests_properties(lt_graphics_tests PROPERTIES TIMEOUT 120)

add_executable(lt_texture_layout_tests
    tests/texture_layout_tests.cpp)
target_link_libraries(lt_texture_layout_tests PRIVATE lt_graphics)
target_include_directories(lt_texture_layout_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_texture_layout_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_texture_layout_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_texture_layout_tests COMMAND lt_texture_layout_tests)
set_tests_properties(lt_texture_layout_tests PROPERTIES TIMEOUT 120)

# La tarjeta debajo del dispositivo, con el adaptador por software de Windows.
add_executable(lt_graphics_host_tests
    tests/host_tests.cpp)
target_link_libraries(lt_graphics_host_tests PRIVATE lt_graphics)
target_include_directories(lt_graphics_host_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_graphics_host_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_graphics_host_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_graphics_host_tests COMMAND lt_graphics_host_tests)
set_tests_properties(lt_graphics_host_tests PROPERTIES TIMEOUT 120)

# The game's memory as the card reads and writes it (CardMemory with lots from the
# console layer), compared byte for byte on the software adapter and a real card.
add_executable(lt_graphics_memory_tests
    tests/memory_tests.cpp)
target_link_libraries(lt_graphics_memory_tests PRIVATE lt_graphics lt_console d3d12 dxgi d3dcompiler)
target_include_directories(lt_graphics_memory_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_graphics_memory_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_graphics_memory_tests PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME lt_graphics_memory_tests COMMAND lt_graphics_memory_tests)
set_tests_properties(lt_graphics_memory_tests PROPERTIES TIMEOUT 300)

# El almacén de sombreadores ya traducidos.
add_executable(lt_shader_store_tests
    tests/shader_store_tests.cpp)
target_link_libraries(lt_shader_store_tests PRIVATE lt_graphics)
target_include_directories(lt_shader_store_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_shader_store_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_shader_store_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_shader_store_tests COMMAND lt_shader_store_tests)
set_tests_properties(lt_shader_store_tests PROPERTIES TIMEOUT 120)

# Los muestreadores del juego pasados a los de la tarjeta.
add_executable(lt_sampler_tests
    tests/sampler_tests.cpp)
target_link_libraries(lt_sampler_tests PRIVATE lt_graphics)
target_include_directories(lt_sampler_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_sampler_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_sampler_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_sampler_tests COMMAND lt_sampler_tests)
set_tests_properties(lt_sampler_tests PROPERTIES TIMEOUT 120)

# La etapa que completa los rectángulos de consola.
add_executable(lt_rectangle_tests
    tests/rectangle_tests.cpp)
target_link_libraries(lt_rectangle_tests PRIVATE lt_graphics d3dcompiler)
target_include_directories(lt_rectangle_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(lt_rectangle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(lt_rectangle_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME lt_rectangle_tests COMMAND lt_rectangle_tests)
set_tests_properties(lt_rectangle_tests PROPERTIES TIMEOUT 120)
