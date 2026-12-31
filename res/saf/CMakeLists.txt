# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# SAF archive pack/extract host tools (res/saf). Mirrors res/saf/Makefile.

set(SAF_FLAGS -Wall -Wextra -Wno-unused-result -Ofast)
set(SAF_CORE "${SKY_ROOT_DIR}/res/saf/saf2_core.c")

set(SAF_TOOLS "")
foreach(_tool saf-make saf-extract)
  set(_src "${SKY_ROOT_DIR}/res/saf/${_tool}.c")
  if(EXISTS "${_src}")
    add_executable(${_tool} "${_src}" "${SAF_CORE}")
    set_target_properties(${_tool} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${SKY_ROOT_DIR}/res/saf"
      OUTPUT_NAME "${_tool}")
    target_include_directories(${_tool} PRIVATE "${SKY_ROOT_DIR}/res/saf")
    target_compile_options(${_tool} PRIVATE ${SAF_FLAGS})
    list(APPEND SAF_TOOLS ${_tool})
  endif()
endforeach()

# Pull SAF pack/extract into the host `tools` aggregate.
if(TARGET tools)
  add_dependencies(tools ${SAF_TOOLS})
endif()
