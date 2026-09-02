add_executable(harness_cli src/main.cpp)
set_target_properties(harness_cli PROPERTIES OUTPUT_NAME harness)
target_link_libraries(harness_cli PRIVATE harness)
