set(LLVM_LINK_COMPONENTS
  DebugInfoDWARF
  Object
  ObjectYAML
  MC
  ${BOLT_TARGETS_TO_BUILD}
  )

add_bolt_unittest(PassTests
  BinaryPassManager.cpp
  EntryRedirect.cpp
  EntryValueAnalysis.cpp
  FarStubSafety.cpp
  Instrumentation.cpp
  InstructionRuns.cpp
  JumpTableBoundsAnalysis.cpp
  LivenessAnalysis.cpp
  LoadsFromCode.cpp
  LongJmp.cpp
  MoveSafety.cpp
  PointerAuthCFIFixup.cpp

  DISABLE_LLVM_LINK_LLVM_DYLIB
  )

target_link_libraries(PassTests
  PRIVATE
  LLVMBOLTCore
  LLVMBOLTRewrite
  LLVMBOLTPasses
  LLVMBOLTProfile
  LLVMBOLTUtils
  )

foreach (tgt ${BOLT_TARGETS_TO_BUILD})
  include_directories(
    ${LLVM_MAIN_SRC_DIR}/lib/Target/${tgt}
    ${LLVM_BINARY_DIR}/lib/Target/${tgt}
  )
  string(TOUPPER "${tgt}" upper)
  target_compile_definitions(PassTests PRIVATE "${upper}_AVAILABLE")
endforeach()
