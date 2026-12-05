cmake_minimum_required(VERSION 3.21)
project(edgls LANGUAGES CXX C)

option(USE_SYSTEM_RAPIDJSON "Use system RapidJSON instead of the git submodule if exists" ON)

# Sources for the executable are specified at end of CMakeLists.txt
add_executable(edgls "")

### Default build type

set(DEFAULT_CMAKE_BUILD_TYPE Release)

# CMAKE_BUILD_TYPE is not available if a multi-configuration generator is used
# (eg Visual Studio generators)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "Setting build type to '${DEFAULT_CMAKE_BUILD_TYPE}' as none \
was specified.")
  set(CMAKE_BUILD_TYPE ${DEFAULT_CMAKE_BUILD_TYPE}
      CACHE STRING "Choose the type of build." FORCE)

  # Set the possible values of build type for cmake-gui
  set_property(CACHE CMAKE_BUILD_TYPE
               PROPERTY STRINGS Debug Release MinSizeRel RelWithDebInfo)
endif()

### Compile options

# Enable C++17 (Required)
set_property(TARGET edgls PROPERTY CXX_STANDARD 17)
set_property(TARGET edgls PROPERTY CXX_STANDARD_REQUIRED ON)
set_property(TARGET edgls PROPERTY CXX_EXTENSIONS OFF)

# CMake sets MSVC for both MSVC and Clang(Windows)
if(MSVC)
  # Common MSVC/Clang(Windows) options
  target_compile_options(edgls PRIVATE
    /nologo
    /EHsc
    /D_CRT_SECURE_NO_WARNINGS # don't try to use MSVC std replacements
    /W3 # roughly -Wall
    /wd4996 # ignore deprecated declaration
    /wd4267 # ignores warning C4267
            # (conversion from 'size_t' to 'type'),
            # roughly -Wno-sign-compare
    /wd4800
    /wd4068 # Disable unknown pragma warning
    /std:c++17
    /Zc:__cplusplus
    $<$<CONFIG:Debug>:/FS>
  )
  # relink system libs
  target_link_libraries(edgls PRIVATE Mincore.lib)
else()
  # Common GCC/Clang(Linux) options
  target_compile_options(edgls PRIVATE
                         -Wall
                         -Wno-sign-compare
                         )

  if(${CMAKE_CXX_COMPILER_ID} STREQUAL GNU)
    target_compile_options(edgls PRIVATE -Wno-return-type -Wno-unused-result)
  endif()

  if(${CMAKE_CXX_COMPILER_ID} STREQUAL Clang)
    target_compile_options(edgls PRIVATE
                           $<$<CONFIG:Debug>:-fno-limit-debug-info>)
  endif()
endif()

### Libraries

find_package(LLVM REQUIRED CONFIG)
if(MSVC AND CMAKE_MSVC_RUNTIME_LIBRARY)
  set_property(TARGET edgls PROPERTY MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")
endif()
message(STATUS "Using LLVM ${LLVM_PACKAGE_VERSION} from ${LLVM_DIR}")

include(cmake/EDG.cmake)
target_link_libraries(edgls PRIVATE edgfe)

# Optional source-only parsing for interactive documents, loaded on first use.
find_path(EDGLS_CLANG_C_INCLUDE clang-c/Index.h HINTS ${LLVM_INCLUDE_DIRS})
if(WIN32)
  find_file(EDGLS_SYNTAX_LIBRARY libclang.dll HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_INSTALL_PREFIX}/bin")
else()
  find_library(EDGLS_SYNTAX_LIBRARY clang HINTS ${LLVM_LIBRARY_DIRS})
endif()
if(EDGLS_CLANG_C_INCLUDE AND EDGLS_SYNTAX_LIBRARY)
  target_include_directories(edgls SYSTEM PRIVATE "${EDGLS_CLANG_C_INCLUDE}")
  target_compile_definitions(edgls PRIVATE EDGLS_SYNTAX_LIBRARY="${EDGLS_SYNTAX_LIBRARY}")
endif()

# The optional focused hover pass needs the project preprocessor so that it sees
# the same active tokens, macro expansions and forced includes as the compiler.
if(EDGLS_CLANG_C_INCLUDE AND EDGLS_SYNTAX_LIBRARY)
  # clangTooling imports the matching LLVM libraries from this same SDK.
  option(EDGLS_CLANG_HOVER "Build the focused Clang preprocessor with the full compiler SDK" ON)
  if(EDGLS_CLANG_HOVER)
    # A compiler install can contain old headers/libraries alongside newer
    # tools. The PCH format is private to the producing compiler.
    find_program(EDGLS_SDK_CLANG NAMES clang HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH)
    if(EDGLS_SDK_CLANG)
      execute_process(COMMAND "${EDGLS_SDK_CLANG}" -dumpversion OUTPUT_VARIABLE _driver_version
                      OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
    if(NOT EDGLS_SDK_CLANG OR _driver_version VERSION_EQUAL LLVM_PACKAGE_VERSION)
      find_package(Clang CONFIG QUIET HINTS "${LLVM_DIR}/../clang" NO_DEFAULT_PATH)
    else()
      message(STATUS "Focused preprocessor disabled: Clang ${_driver_version} and LLVM ${LLVM_PACKAGE_VERSION} differ")
    endif()
  endif()
  if(TARGET clangTooling AND EDGLS_CLANG_HOVER)
    target_sources(edgls PRIVATE src/hover_preprocessor.cc)
    target_link_libraries(edgls PRIVATE clangTooling)
    target_compile_definitions(edgls PRIVATE EDGLS_HOVER_PREPROCESSOR)
  endif()
endif()

option(EDGLS_REQUIRE_FOCUSED_HOVER "Fail configuration if the matching Clang SDK is unavailable" OFF)
if(EDGLS_REQUIRE_FOCUSED_HOVER AND NOT (EDGLS_CLANG_C_INCLUDE AND EDGLS_SYNTAX_LIBRARY AND EDGLS_CLANG_HOVER AND TARGET clangTooling))
  message(FATAL_ERROR "Focused hover requires matching LLVM and Clang development packages and libclang.")
endif()

if(LLVM_LINK_LLVM_DYLIB)
  target_link_libraries(edgls PRIVATE LLVM)
else()
  target_link_libraries(edgls PRIVATE LLVMOption LLVMSupport)
  if(LLVM_VERSION_MAJOR GREATER_EQUAL 16) # llvmorg-16-init-15123-gf09cf34d0062
    target_link_libraries(edgls PRIVATE LLVMTargetParser)
  endif()
endif()

if(NOT LLVM_ENABLE_RTTI)
  # releases.llvm.org libraries are compiled with -fno-rtti
  # The mismatch between libLLVM* and edgls can make libstdc++ std::make_shared return nullptr
  # _Sp_counted_ptr_inplace::_M_get_deleter
  if(MSVC)
    target_compile_options(edgls PRIVATE /GR-)
  else()
    target_compile_options(edgls PRIVATE -fno-rtti)
  endif()
endif()

# Enable threading support
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(edgls PRIVATE Threads::Threads)

if(${CMAKE_SYSTEM_NAME} STREQUAL FreeBSD)
  find_package(Backtrace REQUIRED)
  target_link_libraries(edgls PRIVATE ${Backtrace_LIBRARIES})
  # src/platform_posix.cc uses libthr
  target_link_libraries(edgls PRIVATE thr)
endif()

if(LLVM_ENABLE_ZLIB)
  find_package(ZLIB)
endif()

### Definitions

set_property(SOURCE src/utils.cc APPEND PROPERTY COMPILE_DEFINITIONS
             EDG_BASE_DIRECTORY=R"\(${EDG_DEFAULT_BASE}\)")

### Includes

if(USE_SYSTEM_RAPIDJSON)
  set(RapidJSON_MIN_VERSION "1.1.0")
  find_package(RapidJSON ${RapidJSON_MIN_VERSION} QUIET)
  if(NOT DEFINED RapidJSON_INCLUDE_DIRS AND DEFINED RAPIDJSON_INCLUDE_DIRS)
    set(RapidJSON_INCLUDE_DIRS "${RAPIDJSON_INCLUDE_DIRS}")
  endif()
endif()
if(NOT RapidJSON_FOUND)
  if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/rapidjson/include")
    message(STATUS "Using local RapidJSON")
    set(RapidJSON_INCLUDE_DIRS third_party/rapidjson/include)
  else()
    message(STATUS "Plase initialize rapidJSON git submodule as currently installed version is to old:")
    message(STATUS "git submodule init && git submodule update")
    message(FATAL_ERROR "RapidJSON version is likely too old. See https://github.com/MaskRay/ccls/issues/455")
  endif()
endif()

target_include_directories(edgls PRIVATE src)

foreach(include_dir third_party
    ${LLVM_INCLUDE_DIRS} ${RapidJSON_INCLUDE_DIRS})
  get_filename_component(include_dir_realpath ${include_dir} REALPATH)
  # Don't add as SYSTEM if they are in CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES.
  # It would reorder the system search paths and cause issues with libstdc++'s
  # use of #include_next. See https://github.com/MaskRay/ccls/pull/417
  if(NOT "${include_dir_realpath}" IN_LIST CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
    target_include_directories(edgls SYSTEM PRIVATE ${include_dir})
  endif()
endforeach()

### Install

install(TARGETS edgls RUNTIME DESTINATION bin)

### Sources

target_sources(edgls PRIVATE third_party/siphash.cc third_party/lz4/lib/lz4.c third_party/lz4/lib/xxhash.c)

target_sources(edgls PRIVATE
  src/config.cc
  src/cache_compression.cc
  src/edg/edg.cc
  src/edg_args.cc
  src/filesystem.cc
  src/fuzzy_match.cc
  src/main.cc
  src/indexer.cc
  src/log.cc
  src/lsp.cc
  src/syntax_preview.cc
  src/message_handler.cc
  src/pipeline.cc
  src/platform_posix.cc
  src/platform_win.cc
  src/position.cc
  src/project.cc
  src/query.cc
  src/sema_manager.cc
  src/serializer.cc
  src/test.cc
  src/utils.cc
  src/working_files.cc
)

target_sources(edgls PRIVATE
  src/messages/ccls_call.cc
  src/messages/ccls_info.cc
  src/messages/ccls_inheritance.cc
  src/messages/ccls_member.cc
  src/messages/ccls_navigate.cc
  src/messages/ccls_reload.cc
  src/messages/ccls_vars.cc
  src/messages/initialize.cc
  src/messages/textDocument_code.cc
  src/messages/textDocument_completion.cc
  src/messages/textDocument_definition.cc
  src/messages/textDocument_did.cc
  src/messages/textDocument_foldingRange.cc
  src/messages/textDocument_formatting.cc
  src/messages/textDocument_document.cc
  src/messages/textDocument_hover.cc
  src/messages/textDocument_references.cc
  src/messages/textDocument_rename.cc
  src/messages/textDocument_signatureHelp.cc
  src/messages/workspace.cc
)

### Obtain CCLS version information from Git
### This only happens when cmake is re-run!

if(NOT CCLS_VERSION)
  execute_process(COMMAND git describe --tag --long HEAD
    OUTPUT_VARIABLE CCLS_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

  if(NOT CCLS_VERSION)
    set(CCLS_VERSION "<unknown>")
  endif()
endif()

set_property(SOURCE src/main.cc APPEND PROPERTY
             COMPILE_DEFINITIONS CCLS_VERSION=\"${CCLS_VERSION}\")
set_property(SOURCE src/messages/initialize.cc APPEND PROPERTY
             COMPILE_DEFINITIONS CCLS_VERSION=\"${CCLS_VERSION}\")
