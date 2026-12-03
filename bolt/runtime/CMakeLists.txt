cmake_minimum_required(VERSION 3.31.0)
include(CheckCXXCompilerFlag)
include(CheckIncludeFiles)
include(GNUInstallDirs)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)

project(libbolt_rt_project)

check_include_files(elf.h HAVE_ELF_H)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/config.h.in
               ${CMAKE_CURRENT_BINARY_DIR}/config.h)

# For an Apple target, this archive is built from native Mach-O objects with
# the entry points of the x86-64 Mach-O rewriter. The supported Darwin arm64
# instrumentation archive below is built from ELF objects instead.
if(APPLE)
  set(BOLT_RT_INSTR_SOURCE macho-x86_64/instr.cpp)
else()
  set(BOLT_RT_INSTR_SOURCE instr.cpp)
endif()
add_library(bolt_rt_instr STATIC
  ${BOLT_RT_INSTR_SOURCE}
  ${CMAKE_CURRENT_BINARY_DIR}/config.h
  )
set_target_properties(bolt_rt_instr PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "lib${LLVM_LIBDIR_SUFFIX}")
add_library(bolt_rt_hugify STATIC
  hugify.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/config.h
  )
set_target_properties(bolt_rt_hugify PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "lib${LLVM_LIBDIR_SUFFIX}")

if(NOT BOLT_BUILT_STANDALONE)
  add_custom_command(TARGET bolt_rt_instr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_BINARY_DIR}/lib${LLVM_LIBDIR_SUFFIX}/libbolt_rt_instr.a" "${LLVM_LIBRARY_DIR}")
  add_custom_command(TARGET bolt_rt_hugify POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_BINARY_DIR}/lib${LLVM_LIBDIR_SUFFIX}/libbolt_rt_hugify.a" "${LLVM_LIBRARY_DIR}")
endif()

set(BOLT_RT_FLAGS
  -ffreestanding
  -fno-exceptions
  -fno-rtti
  -fno-stack-protector
  -fPIC
  # Runtime currently assumes omitted frame pointers for functions marked __attribute((naked)).
  # Protect against distros adding -fno-omit-frame-pointer and compiling with GCC.
  # Refs: llvm/llvm-project#148595 https://gcc.gnu.org/bugzilla/show_bug.cgi?id=77882
  -fomit-frame-pointer
  # JITLink currently does not support SHF_COMPRESSED sections with relocations, ensure
  # debug sections are uncompressed to avoid out-of-bounds read and segfault.
  -gz=none
)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64")
  set(BOLT_RT_FLAGS ${BOLT_RT_FLAGS} 
    -mno-sse 
    -mgeneral-regs-only)
endif()
if (CMAKE_SYSTEM_PROCESSOR MATCHES "riscv64")
  set(BOLT_RT_FLAGS ${BOLT_RT_FLAGS})
endif()
if (CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64")
  check_cxx_compiler_flag("-mno-outline-atomics" CXX_SUPPORTS_OUTLINE_ATOMICS)
  if (CXX_SUPPORTS_OUTLINE_ATOMICS)
    set(BOLT_RT_FLAGS ${BOLT_RT_FLAGS} 
      -mno-outline-atomics 
      -mgeneral-regs-only)
  endif()
endif()

# Don't let the compiler think it can create calls to standard libs
target_compile_options(bolt_rt_instr PRIVATE ${BOLT_RT_FLAGS})
target_include_directories(bolt_rt_instr PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(bolt_rt_hugify PRIVATE ${BOLT_RT_FLAGS})
target_include_directories(bolt_rt_hugify PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

install(TARGETS bolt_rt_instr DESTINATION "lib${LLVM_LIBDIR_SUFFIX}")
install(TARGETS bolt_rt_hugify DESTINATION "lib${LLVM_LIBDIR_SUFFIX}")

# libbolt_rt_instr_osx.a is the runtime of instrumented Darwin binaries.
# BOLT_DARWIN_RUNTIME is ON to build and install it with the libraries above,
# or TEST_ONLY to build it only as a part of the target bolt_rt_test_depends.
set(BOLT_DARWIN_RUNTIME OFF CACHE STRING
  "Build libbolt_rt_instr_osx.a: ON, OFF or TEST_ONLY (not built by default, not installed)")
set(DARWIN_RT_ALL "")
if(BOLT_DARWIN_RUNTIME STREQUAL "TEST_ONLY")
  add_custom_target(bolt_rt_test_depends)
elseif(BOLT_DARWIN_RUNTIME)
  set(DARWIN_RT_ALL ALL)
endif()

# This archive is consumed by BOLT's ELF/AArch64 JIT linker, not the host
# linker. Keep the Darwin PCS (including reserved x18) and use ELF relocations.
if(BOLT_DARWIN_RUNTIME AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
    (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")))
  set(DARWIN_RT_TARGET "--target=arm64-apple-macosx14.0-elf")
  set(DARWIN_RT_FLAGS ${DARWIN_RT_TARGET} -ffreestanding -fno-exceptions
    -fno-rtti -fno-stack-protector -fPIC -fvisibility=hidden -mgeneral-regs-only
    -mcpu=generic -ffixed-x18 -mno-outline-atomics -fno-jump-tables
    -fno-stack-check -fno-unwind-tables -fno-asynchronous-unwind-tables -g0)
  # On Darwin CMake adds -arch and uses Apple libtool/ranlib for STATIC
  # libraries. Neither is appropriate for a foreign ELF object. Build this
  # one archive with explicit tools on both hosts (no SDK or sysroot needed).
  # Apple ar cannot index an ELF member; BOLT enumerates archive members
  # directly and needs no table of contents. Linux ar can emit its usual index.
  if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(DARWIN_RT_AR_FLAGS -rcS)
  else()
    set(DARWIN_RT_AR_FLAGS rcs)
  endif()
  set(DARWIN_RT_OBJ "${CMAKE_CURRENT_BINARY_DIR}/instr-darwin-aarch64.o")
  set(DARWIN_RT_DIR "${CMAKE_CURRENT_BINARY_DIR}/lib${LLVM_LIBDIR_SUFFIX}")
  set(DARWIN_RT_LIB "${DARWIN_RT_DIR}/libbolt_rt_instr_osx.a")
  execute_process(COMMAND "${CMAKE_CXX_COMPILER}" ${DARWIN_RT_FLAGS}
                  -x c++ -c /dev/null -o /dev/null
                  RESULT_VARIABLE DARWIN_RT_UNAVAILABLE ERROR_QUIET)
  if(NOT DARWIN_RT_UNAVAILABLE)
    add_custom_command(OUTPUT "${DARWIN_RT_LIB}"
      BYPRODUCTS "${DARWIN_RT_OBJ}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${DARWIN_RT_DIR}"
      COMMAND "${CMAKE_CXX_COMPILER}" ${DARWIN_RT_FLAGS} -std=c++17 -O2
              -c "${CMAKE_CURRENT_SOURCE_DIR}/darwin/instr.cpp"
              -o "${DARWIN_RT_OBJ}"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${DARWIN_RT_LIB}"
      COMMAND "${CMAKE_AR}" ${DARWIN_RT_AR_FLAGS} "${DARWIN_RT_LIB}" "${DARWIN_RT_OBJ}"
      DEPENDS CMakeLists.txt darwin/instr.cpp instr_common.h common.h platform.h
              sys_darwin_aarch64.h
      VERBATIM)
    add_custom_target(bolt_rt_instr_osx ${DARWIN_RT_ALL} DEPENDS "${DARWIN_RT_LIB}")
    if(DARWIN_RT_ALL)
      install(FILES "${DARWIN_RT_LIB}" DESTINATION "lib${LLVM_LIBDIR_SUFFIX}")
    else()
      add_dependencies(bolt_rt_test_depends bolt_rt_instr_osx)
    endif()
  elseif(DARWIN_RT_ALL)
    message(FATAL_ERROR "Clang cannot build the Darwin arm64 BOLT runtime (${DARWIN_RT_TARGET})")
  endif()
elseif(DARWIN_RT_ALL AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  add_library(bolt_rt_instr_osx STATIC macho-x86_64/instr.cpp)
  target_compile_options(bolt_rt_instr_osx PRIVATE
    -target x86_64-apple-darwin19.6.0 ${BOLT_RT_FLAGS})
  set_target_properties(bolt_rt_instr_osx PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "lib${LLVM_LIBDIR_SUFFIX}")
  target_include_directories(bolt_rt_instr_osx PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  install(TARGETS bolt_rt_instr_osx DESTINATION "lib${LLVM_LIBDIR_SUFFIX}")
elseif(DARWIN_RT_ALL)
  message(FATAL_ERROR "The Darwin arm64 BOLT runtime needs Clang on Linux or macOS")
endif()

if(NOT TARGET bolt_rt_instr_osx)
  # Not built by this configuration: do not keep the archive of an earlier one.
  # The tests require this file, among other things, for the runtime to count as
  # available.
  file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/lib${LLVM_LIBDIR_SUFFIX}/libbolt_rt_instr_osx.a")
endif()

if(TARGET bolt_rt_instr_osx AND NOT BOLT_BUILT_STANDALONE)
  add_custom_command(TARGET bolt_rt_instr_osx POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_BINARY_DIR}/lib${LLVM_LIBDIR_SUFFIX}/libbolt_rt_instr_osx.a" "${LLVM_LIBRARY_DIR}")
endif()
