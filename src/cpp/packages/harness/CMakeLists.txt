add_library(harness
  src/config.cpp
  src/tool_runner.cpp
  src/loop.cpp
  src/prompt.cpp
)
target_include_directories(harness PUBLIC include)
target_link_libraries(harness PUBLIC nlohmann_json::nlohmann_json)

set(FIXTURE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)

foreach(suite config tool_runner loop)
  add_executable(${suite}_tests tests/${suite}_tests.cpp)
  target_link_libraries(${suite}_tests PRIVATE harness testing)
  target_compile_definitions(${suite}_tests PRIVATE
    REPO_ROOT="${CMAKE_SOURCE_DIR}"
    FIXTURE_DIR="${FIXTURE_DIR}"
    PYTHON_PATH="${Python3_EXECUTABLE}"
  )
  add_test(NAME ${suite} COMMAND ${suite}_tests)
endforeach()
