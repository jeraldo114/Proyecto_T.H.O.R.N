# Motor C++ de T.H.O.R.N: servidor local propio sobre llama.cpp.
cmake_minimum_required(VERSION 3.21)
project(thorn_engine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LLAMA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/llama.cpp)
if (NOT EXISTS ${LLAMA_DIR}/CMakeLists.txt)
    message(FATAL_ERROR "Falta llama.cpp. Ejecuta antes: python tools/fetch_llama_cpp.py")
endif()

# NOTA DEL OPERADOR: compilamos solo lo que el motor usa. Sin servidor ni herramientas
# de llama.cpp, sin HTTPS (el motor no sale a Internet) y sin descargas en la compilación.
set(BUILD_SHARED_LIBS  OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON ON  CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS    OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER   OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_APP      OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_UI       OFF CACHE BOOL "" FORCE)
set(LLAMA_CONNECT        OFF CACHE BOOL "" FORCE)
set(LLAMA_OPENSSL        OFF CACHE BOOL "" FORCE)
set(LLAMA_SUBPROCESS     OFF CACHE BOOL "" FORCE)
set(LLAMA_LLGUIDANCE     OFF CACHE BOOL "" FORCE)
add_subdirectory(${LLAMA_DIR} llama.cpp EXCLUDE_FROM_ALL)

# Núcleo del motor: protocolo y generación, sin red. Lo usan el servidor y las pruebas.
add_library(thorn_engine_core STATIC src/protocol.cpp src/engine.cpp)
target_include_directories(thorn_engine_core PUBLIC src)
target_link_libraries(thorn_engine_core PUBLIC llama llama-common vendor::nlohmann)

add_executable(thorn-engine src/main.cpp)
target_link_libraries(thorn-engine PRIVATE thorn_engine_core vendor::cpp-httplib)
if (WIN32)
    target_link_libraries(thorn-engine PRIVATE ws2_32)
endif()

if (MSVC)
    target_compile_options(thorn_engine_core PRIVATE /W4 /utf-8)
    target_compile_options(thorn-engine PRIVATE /W4 /utf-8)
    # getenv solo lee THORN_ENGINE_TOKEN al arrancar; el aviso de MSVC no aplica aquí.
    target_compile_definitions(thorn-engine PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(thorn_engine_core PRIVATE -Wall -Wextra)
    target_compile_options(thorn-engine PRIVATE -Wall -Wextra)
endif()

option(THORN_ENGINE_TESTS "Compilar las pruebas del motor" ON)
if (THORN_ENGINE_TESTS)
    enable_testing()
    add_executable(thorn-engine-tests tests/protocol_test.cpp)
    target_link_libraries(thorn-engine-tests PRIVATE thorn_engine_core)
    if (MSVC)
        target_compile_options(thorn-engine-tests PRIVATE /utf-8)
    endif()
    add_test(NAME protocolo COMMAND thorn-engine-tests)
endif()
