add_dolphin_test(MMIOTest MMIOTest.cpp)

if(ENABLE_VR)
  add_dolphin_test(AgentServerTest
    AgentServer/AgentInputTest.cpp
    AgentServer/CallGateTest.cpp
    AgentServer/CodeAnalysisTest.cpp
    AgentServer/HttpParserTest.cpp
    AgentServer/McpServerTest.cpp
    AgentServer/OverrideSessionTest.cpp
    AgentServer/PointerScanTest.cpp
    AgentServer/ToolRegistryTest.cpp
    AgentServer/TransformScanTest.cpp
  )
  if(NOT MSVC)
    target_compile_options(AgentServerTest PRIVATE -fexceptions)
  endif()
  add_dolphin_test(IssueReportTest IssueReport/ReportTest.cpp)
  add_dolphin_test(VRPatchTest
    VRPatch/ArmCannonPatchTest.cpp
    VRPatch/FirstPersonPatchTest.cpp
    VRPatch/FrameRatePatchTest.cpp
    VRPatch/MetroidStatePatchTest.cpp
    VRPatch/VRPatchTest.cpp
  )
endif()
add_dolphin_test(PageFaultTest PageFaultTest.cpp)
add_dolphin_test(CoreTimingTest CoreTimingTest.cpp)
add_dolphin_test(PatchAllowlistTest PatchAllowlistTest.cpp)

add_dolphin_test(DSPAcceleratorTest DSP/DSPAcceleratorTest.cpp)
add_dolphin_test(DSPAssemblyTest
  DSP/DSPAssemblyTest.cpp
  DSP/DSPTestBinary.cpp
  DSP/DSPTestText.cpp
  DSP/HermesBinary.cpp
  DSP/HermesText.cpp
)

add_dolphin_test(ESFormatsTest IOS/ES/FormatsTest.cpp)

add_dolphin_test(WiimoteMotionTrackerTest HW/WiimoteMotionTrackerTest.cpp)

add_dolphin_test(FileSystemTest IOS/FS/FileSystemTest.cpp)

add_dolphin_test(SkylandersTest IOS/USB/SkylandersTest.cpp)

if(_M_X86_64)
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
    PowerPC/Jit64Common/ConvertDoubleToSingle.cpp
    PowerPC/Jit64Common/Fres.cpp
    PowerPC/Jit64Common/Frsqrte.cpp
  )
elseif(_M_ARM_64)
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
    PowerPC/JitArm64/ConvertSingleDouble.cpp
    PowerPC/JitArm64/FPRF.cpp
    PowerPC/JitArm64/Fres.cpp
    PowerPC/JitArm64/Frsqrte.cpp
    PowerPC/JitArm64/MovI2R.cpp
  )
else()
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
  )
endif()

target_sources(PowerPCTest PRIVATE
  PowerPC/TestValues.h
  StubJit.h
)
