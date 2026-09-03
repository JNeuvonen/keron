file(GLOB HARNESS_SRC CONFIGURE_DEPENDS src/*.cpp)

add_executable(harness ${HARNESS_SRC})
target_include_directories(harness PUBLIC include)
target_link_libraries(harness PUBLIC nlohmann_json::nlohmann_json httplib::httplib Threads::Threads)
target_compile_definitions(harness PRIVATE CL100K_RANKS_PATH="${CL100K_RANKS}")

set(HARNESS_LIB_SRC ${HARNESS_SRC})
list(FILTER HARNESS_LIB_SRC EXCLUDE REGEX "/main\\.cpp$")
add_library(harness_lib ${HARNESS_LIB_SRC})
target_include_directories(harness_lib PUBLIC include)
target_link_libraries(harness_lib PUBLIC nlohmann_json::nlohmann_json httplib::httplib Threads::Threads)
target_compile_definitions(harness_lib PUBLIC CL100K_RANKS_PATH="${CL100K_RANKS}")

set(FIXTURE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)

file(GLOB HARNESS_TESTS CONFIGURE_DEPENDS tests/*_tests.cpp)
foreach(test_src ${HARNESS_TESTS})
  get_filename_component(suite ${test_src} NAME_WE)
  add_executable(${suite} ${test_src})
  target_link_libraries(${suite} PRIVATE harness_lib)
  target_compile_definitions(${suite} PRIVATE
    REPO_ROOT="${CMAKE_SOURCE_DIR}"
    FIXTURE_DIR="${FIXTURE_DIR}"
    PYTHON_PATH="${Python3_EXECUTABLE}"
  )
  add_test(NAME ${suite} COMMAND ${suite})
endforeach()
