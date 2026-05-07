find_package(GTest)

# Multi-node aggregation end-to-end smoke test. Doesn't depend on GTest;
# only requires Python 3 + a working knvtop binary. Skipped if Python isn't
# present.
if(BUILD_TESTING)
  find_program(PYTHON3_EXEC python3)
  if(PYTHON3_EXEC)
    add_test(
      NAME agent_smoke
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/agent_smoke.sh $<TARGET_FILE:nvtop>
    )
  endif()
endif()

if (BUILD_TESTING AND GTest_FOUND)

  option(THOROUGH_TESTING "Enable extensive testing (takes hours, e.g., use once per release)" OFF)

  # Create a library for testing
  add_library(testLib
    ${PROJECT_SOURCE_DIR}/src/interface_layout_selection.c
    ${PROJECT_SOURCE_DIR}/src/extract_processinfo_fdinfo.c
    ${PROJECT_SOURCE_DIR}/src/interface_options.c
    ${PROJECT_SOURCE_DIR}/src/ini.c
  )
  target_include_directories(testLib PUBLIC
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_BINARY_DIR}/include)

  # Tests
  add_executable(
    interfaceTests
    interfaceTests.cpp
  )
  target_link_libraries(interfaceTests PRIVATE testLib GTest::gtest_main)
  gtest_discover_tests(interfaceTests)

  if (THOROUGH_TESTING)
    target_compile_definitions(interfaceTests PRIVATE THOROUGH_TESTING)
  endif()


endif()
