file(GLOB_RECURSE TEST_SOURCES "*.cpp")

add_executable(wemu_tests ${TEST_SOURCES})

find_program(WEMU_GLSLANG_VALIDATOR glslangValidator)
find_program(WEMU_SPIRV_VAL spirv-val)
if(WEMU_GLSLANG_VALIDATOR AND WEMU_SPIRV_VAL)
    target_compile_definitions(wemu_tests PRIVATE
        WEMU_GLSLANG_VALIDATOR="${WEMU_GLSLANG_VALIDATOR}"
        WEMU_SPIRV_VAL="${WEMU_SPIRV_VAL}"
    )
endif()

# Repository root, for tests that boot the homebrew titles in games/.
get_filename_component(WEMU_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
target_compile_definitions(wemu_tests PRIVATE WEMU_SOURCE_ROOT="${WEMU_SOURCE_ROOT}")

target_include_directories(wemu_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_options(wemu_tests PRIVATE -Wno-overflow)

target_link_libraries(wemu_tests
        PRIVATE
        core
        gtest
        gtest_main
)

include(GoogleTest)
add_test(NAME wemu_tests COMMAND wemu_tests)

if(ENABLE_COVERAGE)
    target_compile_options(wemu_tests PRIVATE --coverage -O0 -g)
    target_link_options(wemu_tests PRIVATE --coverage)
endif()
