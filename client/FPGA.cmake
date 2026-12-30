#-----------------------------------------------------------------------------
# Copyright (C) Proxmark3 contributors. See AUTHORS.md for details.
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# See LICENSE.txt for the text of the license.
#-----------------------------------------------------------------------------
option(FPGA_ON_DEMAND "Enable automatic and manual loading of Xilinx images from the client" OFF)
add_library(pm3_fpga_images INTERFACE)
if (NOT FPGA_ON_DEMAND)
    return()
endif ()

set(PM3_BITS)
foreach (role lf hf felica hf_15)
    list(APPEND PM3_BITS "${PM3_ROOT}/fpga/fpga_pm3_${role}.bit" "${PM3_ROOT}/fpga/fpga_pm3_ult_${role}.bit")
endforeach()
list(APPEND PM3_BITS "${PM3_ROOT}/fpga/fpga_icopyx_hf.bit")
set(PM3_BITS_HEADER "${CMAKE_CURRENT_BINARY_DIR}/fpga_pm3_data.h")
add_custom_command(
    OUTPUT ${PM3_BITS_HEADER}
    COMMAND sh ${PM3_ROOT}/tools/mkfpga.sh ${PM3_BITS_HEADER} ${PM3_BITS}
    DEPENDS ${PM3_ROOT}/tools/mkfpga.sh ${PM3_BITS}
    VERBATIM)
add_custom_target(pm3_fpga_header DEPENDS ${PM3_BITS_HEADER})
add_dependencies(pm3_fpga_images pm3_fpga_header)
target_compile_definitions(pm3_fpga_images INTERFACE FPGA_ON_DEMAND)
target_include_directories(pm3_fpga_images INTERFACE ${CMAKE_CURRENT_BINARY_DIR})
