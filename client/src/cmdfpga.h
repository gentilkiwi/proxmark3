#ifndef CMD_FPGA_H
#define CMD_FPGA_H

#include "common.h"

int CmdFPGA(const char *Cmd);
int pm5_fpga_upgrade(const char *filename, bool sram_mode);
bool pm5_fpga_image_usercode(uint32_t *usercode);
int pm5_fpga_upgrade_if_outdated(void);

#ifdef FPGA_ON_DEMAND
bool IfPm3FpgaOnDemand(void);
int CmdHwFpga(const char *Cmd);
const uint8_t *pm3_fpga_payload(uint8_t target, size_t *length);
#endif

#endif // CMD_FPGA_H
