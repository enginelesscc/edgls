# Build the editor database from individual source files, including dependencies
# that enable unity builds in their own project configuration.
function(edgls_disable_unity directory)
  get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(target IN LISTS targets)
    set_property(TARGET "${target}" PROPERTY UNITY_BUILD OFF)
  endforeach()
  get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(child IN LISTS children)
    edgls_disable_unity("${child}")
  endforeach()
endfunction()

cmake_language(DEFER CALL edgls_disable_unity "${CMAKE_SOURCE_DIR}")
