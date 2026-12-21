cmake_minimum_required(VERSION 3.16)
project(mfjs LANGUAGES C CXX)

set(MOZJS_DIR "${CMAKE_SOURCE_DIR}/spidermonkey/install" CACHE PATH "What spidermonkey/build.sh installed")

get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT multi_config AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Debug or Release" FORCE)
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "SpiderMonkey's headers need clang 19 or later; on Windows, configure with -T ClangCL.")
endif()

# ---- SpiderMonkey ----

file(GLOB mozjs_headers "${MOZJS_DIR}/include/mozjs-*")
if(NOT mozjs_headers)
  message(FATAL_ERROR "No SpiderMonkey in ${MOZJS_DIR}: run spidermonkey/build.sh or set MOZJS_DIR.")
endif()
get_filename_component(mozjs_name "${mozjs_headers}" NAME) # such as mozjs-157a1
add_library(mozjs SHARED IMPORTED)
set(mozjs_library "${MOZJS_DIR}/lib/${CMAKE_SHARED_LIBRARY_PREFIX}${mozjs_name}${CMAKE_SHARED_LIBRARY_SUFFIX}")
set_target_properties(mozjs PROPERTIES
  IMPORTED_LOCATION "${mozjs_library}"
  IMPORTED_IMPLIB "${MOZJS_DIR}/lib/${mozjs_name}.lib"
  INTERFACE_INCLUDE_DIRECTORIES "${mozjs_headers}")

# ---- mfjs ----

add_library(mfjs SHARED src/mfjs.cc)
set_target_properties(mfjs PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  CXX_VISIBILITY_PRESET hidden
  PUBLIC_HEADER include/mfjs.h)
target_include_directories(mfjs PUBLIC include)
target_compile_definitions(mfjs PRIVATE MFJS_BUILD)
target_link_libraries(mfjs PRIVATE mozjs)
if(WIN32)
  target_compile_definitions(mfjs PRIVATE XP_WIN _CRT_SECURE_NO_WARNINGS _CRT_USE_BUILTIN_OFFSETOF)
  target_compile_options(mfjs PRIVATE /GR- /W3 -Wno-invalid-offsetof)
else()
  target_compile_definitions(mfjs PRIVATE XP_UNIX)
  target_compile_options(mfjs PRIVATE -fno-rtti -Wall -Wno-invalid-offsetof)
  if(APPLE)
    set_target_properties(mfjs PROPERTIES INSTALL_RPATH "@loader_path")
  else()
    set_target_properties(mfjs PROPERTIES INSTALL_RPATH "$ORIGIN")
  endif()
endif()

# ---- Test ----

enable_testing()
add_executable(mfjs-test tests/test.c)
target_link_libraries(mfjs-test PRIVATE mfjs)
set_target_properties(mfjs-test PROPERTIES C_STANDARD 11)
if(WIN32)
  target_compile_definitions(mfjs-test PRIVATE _CRT_SECURE_NO_WARNINGS)
  # With shadow stacks, as programs of .NET 9 and later have them
  target_link_options(mfjs-test PRIVATE /CETCOMPAT)
  add_custom_command(TARGET mfjs-test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_FILE:mfjs> "${mozjs_library}" $<TARGET_FILE_DIR:mfjs-test>)
endif()
add_test(NAME contract COMMAND mfjs-test)

# ---- Installation: the layout of the release archives, and of MFJS_DIR for the bindings ----

install(TARGETS mfjs
  RUNTIME DESTINATION bin
  LIBRARY DESTINATION lib
  ARCHIVE DESTINATION lib
  PUBLIC_HEADER DESTINATION include)
if(WIN32)
  install(FILES "${mozjs_library}" DESTINATION bin)
else()
  install(PROGRAMS "${mozjs_library}" DESTINATION lib)
endif()
install(FILES LICENSE "${MOZJS_DIR}/share/spidermonkey-license.html" DESTINATION licenses)
