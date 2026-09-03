cmake_minimum_required(VERSION 3.24)
project(genericharness LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_compile_options(-Wall -Wextra)

# Pinned release fetched at configure time. No package manager, matching ron.
include(FetchContent)
set(JSON_BuildTests OFF CACHE INTERNAL "")
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(httplib
  URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.18.3.tar.gz
)
FetchContent_MakeAvailable(httplib)

# cl100k ranks for local prompt_tokens / compaction. Data file, not a tokenizer library.
set(CL100K_RANKS "${CMAKE_BINARY_DIR}/cl100k_base.tiktoken")
file(DOWNLOAD
  "https://openaipublic.blob.core.windows.net/encodings/cl100k_base.tiktoken"
  "${CL100K_RANKS}"
  EXPECTED_HASH SHA256=223921b76ee99bde995b7ff738513eef100fb51d18c93597a113bcffe865b2a7
)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_package(Threads REQUIRED)

enable_testing()
add_subdirectory(src/harness)
