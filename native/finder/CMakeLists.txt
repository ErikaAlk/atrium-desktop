file(GLOB finder_sources CONFIGURE_DEPENDS src/finder/*.cpp)
list(REMOVE_ITEM finder_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/finder/padrao.cpp")
set_property(SOURCE finder.rc PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/finder.ico")
add_executable(atrium_finder WIN32 ${finder_sources} src/menu/context_menu.cpp material.cpp associations.cpp finder.rc)
target_link_libraries(atrium_finder PRIVATE atrium_core_lib ktmw32)
add_custom_command(TARGET atrium_finder POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/icons" "$<TARGET_FILE_DIR:atrium_finder>/icons")
target_compile_options(atrium_finder PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W3;/WX-;/permissive>")
set_target_properties(atrium_finder PROPERTIES OUTPUT_NAME AtriumFinder RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
