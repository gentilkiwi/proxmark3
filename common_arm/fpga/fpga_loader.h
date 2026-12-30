//-----------------------------------------------------------------------------
// Copyright (C) Proxmark3 contributors. See AUTHORS.md for details.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// See LICENSE.txt for the text of the license.
//-----------------------------------------------------------------------------
// Routines to load the FPGA image, and then to configure the FPGA's major
// mode once it is configured.
//-----------------------------------------------------------------------------
#ifndef __FPGALOADER_H
#define __FPGALOADER_H

#include "common.h"
#include "fpga.h"

int FpgaGetCurrent(void);
const char *FpgaGetCurrentVersionString(void);
// True if the requested image is ready, including a cache hit.
bool FpgaDownloadAndGo(int bitstream_target) __attribute__((warn_unused_result));
bool FpgaDownloadAndGo_keep_EM(int bitstream_target) __attribute__((warn_unused_result));
void FpgaResetBitstream(void);

#ifdef FPGA_ON_DEMAND
#include "pm3_cmd.h"
// Only set during a framed host command. The caller owns this scratch packet.
extern PacketCommandNG *g_fpga_transfer;
bool FpgaHasEmbedded(int target);
bool FpgaTakeDeferred(PacketCommandNG *packet);
void FpgaPm3Status(fpga_pm3_status_t *status);
int FpgaPm3Start(uint8_t target, uint32_t length);
int FpgaPm3Write(uint32_t offset, const uint8_t *data, size_t length);
int FpgaPm3Finish(void);
int FpgaPm3Restore(uint8_t target);
void FpgaPm3Abort(void);
void FpgaPm3Off(void);
#endif

#endif
