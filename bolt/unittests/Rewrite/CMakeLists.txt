set(LLVM_LINK_COMPONENTS
  BinaryFormat
  DebugInfoDWARF
  Object
  ObjectYAML
  Support
  )

if ("AArch64" IN_LIST BOLT_TARGETS_TO_BUILD)
  set(linker_tests JITLinkLinkerTest.cpp)
  list(APPEND LLVM_LINK_COMPONENTS AArch64AsmParser AArch64Disassembler)
  # The image of these tests initializes every target of BOLT.
  set(unwind_tests BinarySectionMachOTest.cpp MachOLandingLayoutTest.cpp
      MachOSkippedFunctionsTest.cpp MachOUnwindRewriterTest.cpp)
  list(APPEND LLVM_LINK_COMPONENTS MC ${BOLT_TARGETS_TO_BUILD})
else()
  set(LLVM_OPTIONAL_SOURCES BinarySectionMachOTest.cpp JITLinkLinkerTest.cpp
      MachOLandingLayoutTest.cpp MachOSkippedFunctionsTest.cpp
      MachOUnwindRewriterTest.cpp)
endif()

add_bolt_unittest_with_input_files(RewriteTests
  ${linker_tests}
  MachODyldInfoTest.cpp
  MachOFDEsTest.cpp
  MachOInstrumentationHooksTest.cpp
  MachORoomTest.cpp
  MachOTestUtils.cpp
  MachOUnsupportedOptionsTest.cpp
  MachOWriter.cpp
  MachOWriterDyldTest.cpp
  MachOWriterSignTest.cpp
  MachOUnwindInfoTest.cpp
  ${unwind_tests}

  # FIXME RewriteTests uses `llvm::detail::TakeError(llvm::Error)` and
  #       `llvm::unittest::getInputFileDirectory()`, but linking to
  #       LLVMTestingSupport introduces a transitive dependency on the
  #       dynamic LLVM library when LLVM_LINK_LLVM_DYLIB is ON.
  ${LLVM_MAIN_SRC_DIR}/lib/Testing/Support/Error.cpp
  ${LLVM_MAIN_SRC_DIR}/lib/Testing/Support/SupportHelpers.cpp

  DISABLE_LLVM_LINK_LLVM_DYLIB
  )

target_link_libraries(RewriteTests
  PRIVATE
  LLVMBOLTRewrite
  )
