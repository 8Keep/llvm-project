add_custom_target(BoltUnitTests)
set_target_properties(BoltUnitTests PROPERTIES FOLDER "BOLT/Tests")

function(add_bolt_unittest test_dirname)
  add_unittest(BoltUnitTests ${test_dirname} ${ARGN})
endfunction()

# A unit test that reads files from the Inputs directory next to its sources.
function(add_bolt_unittest_with_input_files test_dirname)
  add_unittest_with_input_files(BoltUnitTests ${test_dirname} ${ARGN})
endfunction()

# Headers that the tests of more than one directory use.
include_directories(${CMAKE_CURRENT_SOURCE_DIR})

add_subdirectory(Core)
add_subdirectory(Profile)
add_subdirectory(Passes)
add_subdirectory(Rewrite)
