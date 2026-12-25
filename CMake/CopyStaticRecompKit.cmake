# Copies what a module build needs (Tools/StaticRecomp) next to Dolphin, in StaticRecompKit, with the
# source tree's layout: the scripts and the module template find the rest by relative paths.
#
# cmake -Dsource=<source tree> -Dkit=<StaticRecompKit folder> -P CopyStaticRecompKit.cmake
if(NOT DEFINED source OR NOT DEFINED kit)
  message(FATAL_ERROR "`source` and `kit` must be defined")
endif()

file(COPY "${source}/Tools/StaticRecomp" DESTINATION "${kit}/Tools"
  PATTERN "__pycache__" EXCLUDE)
file(COPY "${source}/Externals/GXRuntime" DESTINATION "${kit}/Externals")
file(COPY "${source}/Source/Core/Core/PowerPC/StaticRecomp/StaticRecompABI.h"
  DESTINATION "${kit}/Source/Core/Core/PowerPC/StaticRecomp")
