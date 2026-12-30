//-----------------------------------------------------------------------------
// Copyright (C) Jonathan Westhues, April 2006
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
#include "fpga_loader.h"
#ifdef FPGA_ON_DEMAND
#include "cmd.h"
#endif
#include "fpga_apis.h"

#include "proxmark3_arm.h"
#include "appmain.h"
#include "BigBuf.h"
#include "ticks_apis.h"
#include "dbprint.h"
#include "fpga.h"
#include "string.h"

#include "lz4.h"       // uncompress

typedef struct {
    LZ4_streamDecode_t *lz4StreamDecode;
    char *next_in;
    int avail_in;
    uint8_t *cursor;
    uint8_t *end;
} lz4_stream_t;

typedef lz4_stream_t *lz4_streamp_t;

// this is where the bitstreams are located in memory:
extern uint32_t _binary_obj_fpga_all_bit_z_start[], _binary_obj_fpga_all_bit_z_end[];

// remember which version of the bitstream we have already downloaded to the FPGA
// For high-capacity FPGA chips, the FPGA firmware may have been merged,
// and this flag can let us know which mode it is running in?
static int downloaded_bitstream = FPGA_BITSTREAM_UNKNOWN;

#ifdef FPGA_ON_DEMAND
PacketCommandNG *g_fpga_transfer;
static bool loaded_from_client;
static uint8_t pending_target;
static uint32_t received;
static bool requested_from_client;

// A command can already be on the wire when we ask for the first block.
// Keep one NG packet outside BigBuf, which the radio driver will reuse.
// Only the main loop may consume it, after the current handler returns.
static PacketCommandNG deferred;
static bool quit_after_deferred;
// Only the link that started a transfer may supply data or confirm DONE.
static bool transfer_usb, transfer_fpc;

static bool same_transport(void) {
    return g_reply_via_usb == transfer_usb && g_reply_via_fpc == transfer_fpc;
}

bool FpgaTakeDeferred(PacketCommandNG *packet) {
    if (!deferred.ng) {
        return false;
    }
    *packet = deferred;
    memset(&deferred, 0, sizeof(deferred));
    if (quit_after_deferred) {
        deferred.ng = true;
        deferred.cmd = CMD_QUIT_SESSION;
        quit_after_deferred = false;
    }
    g_reply_via_usb = transfer_usb;
    g_reply_via_fpc = transfer_fpc;
    return true;
}

static bool receive_block(PacketCommandNG *block) {
    uint32_t start = GetTickCount();
    do {
        WDT_HIT();
        int res = receive_ng(block);
        if (res == PM3_ENODATA) {
            continue;
        }
        if (res != PM3_SUCCESS) {
            g_reply_via_usb = transfer_usb;
            g_reply_via_fpc = transfer_fpc;
            return false;
        }
        if (!same_transport()) {
            // A different transport cannot interrupt or join this transfer.
            if (block->cmd != CMD_FPGA_BITSTREAM_REQUEST) {
                reply_ng(block->cmd, PM3_EOPABORTED, NULL, 0);
            }
            g_reply_via_usb = transfer_usb;
            g_reply_via_fpc = transfer_fpc;
            continue;
        }
        if (block->cmd == CMD_FPGA_BITSTREAM_REQUEST) {
            return block->ng;
        }
        if (block->cmd == CMD_FPGA_BITSTREAM_CONFIG_ABORT || block->cmd == CMD_BREAK_LOOP) {
            if (!block->ng || block->length) {
                reply_ng(block->cmd, PM3_EINVARG, NULL, 0);
                continue;
            }
            if (block->cmd == CMD_FPGA_BITSTREAM_CONFIG_ABORT) {
                reply_ng(block->cmd, PM3_SUCCESS, NULL, 0);
            }
            return false;
        }
        if (block->ng && !deferred.ng) {
            deferred = *block;
        } else if (block->ng && block->cmd == CMD_QUIT_SESSION && !block->length) {
            // A script can close immediately after a second no-reply command.
            // Keep the connection alive until both have run.
            quit_after_deferred = true;
        } else {
            reply_ng(block->cmd, PM3_EOPABORTED, NULL, 0);
        }
    } while (GetTickCountDelta(start) < 750);
    return false;
}

static bool request_fpga(uint8_t target, PacketCommandNG *block) {
    static uint16_t transfer;
    fpga_pm3_request_t req = {.version = FPGA_PM3_VERSION, .target = target, .transfer = ++transfer};
    if (FpgaPm3Start(target, FPGA_PAYLOAD_SIZE) != PM3_SUCCESS) {
        goto fail;
    }
    while (received < FPGA_PAYLOAD_SIZE) {
        req.offset = received;
        if (reply_ng(CMD_FPGA_BITSTREAM_REQUEST, PM3_SUCCESS, (uint8_t *)&req, sizeof(req)) != PM3_SUCCESS) {
            goto fail;
        }
        if (!receive_block(block)) {
            goto fail;
        }
        size_t len = MIN(FPGA_PM3_BLOCK_SIZE, FPGA_PAYLOAD_SIZE - received);
        if (block->length != sizeof(req) + len ||
                memcmp(block->data.asBytes, &req, sizeof(req)) ||
                FpgaPm3Write(req.offset, block->data.asBytes + sizeof(req), len) != PM3_SUCCESS) {
            goto fail;
        }
    }
    if (FpgaPm3Finish() == PM3_SUCCESS) {
        requested_from_client = true;
        return true;
    }

fail:
    FpgaPm3Abort();
    // Discard queued work instead of replaying it after a failed transfer.
    while (FpgaTakeDeferred(block)) {
        reply_ng(block->cmd, PM3_EOPABORTED, NULL, 0);
    }
    return false;
}
#endif

//----------------------------------------------------------------------------
// Uncompress (inflate) the FPGA data. Returns one decompressed byte with each call.
//----------------------------------------------------------------------------
static int get_from_fpga_stream(lz4_streamp_t compressed_fpga_stream, uint8_t *output_buffer) {
    if (compressed_fpga_stream->cursor == compressed_fpga_stream->end) { // need more data
        int cmp_bytes = 0;
        if (compressed_fpga_stream->avail_in >= 4) {
            memcpy(&cmp_bytes, compressed_fpga_stream->next_in, sizeof(int));
        }
        // the block must fit in what is left of this bitstream's stream
        if (cmp_bytes <= 0 || cmp_bytes > compressed_fpga_stream->avail_in - 4) {
            Dbprintf("FPGA stream ended early");
            return -1;
        }
        compressed_fpga_stream->next_in += 4;
        compressed_fpga_stream->avail_in -= cmp_bytes + 4;
        int res = LZ4_decompress_safe_continue(compressed_fpga_stream->lz4StreamDecode,
                                               compressed_fpga_stream->next_in,
                                               (char *)output_buffer,
                                               cmp_bytes,
                                               FPGA_RING_BUFFER_BYTES);
        if (res <= 0) {
            Dbprintf("inflate returned: %d", res);
            return -1;
        }
        compressed_fpga_stream->next_in += cmp_bytes;
        compressed_fpga_stream->cursor = output_buffer;
        compressed_fpga_stream->end = output_buffer + res;
    }
    return *compressed_fpga_stream->cursor++;
}

static int bitstream_target_to_index(int bitstream_target) {
    if (bitstream_target < FPGA_BITSTREAM_MIN || bitstream_target > FPGA_BITSTREAM_MAX) {
        return -1;
    }
#ifdef FPGA_NO_EMBED
    return -1;
#elif defined XC3 || defined PM5
    // All modes share the same physical image.
    return 0;
#else
    for (int i = 0; i < g_fpga_bitstream_num; i++) {
        if (g_fpga_version_information[i].target_config == (FPGA_config)bitstream_target) {
            return i;
        }
    }
    return -1;
#endif
}

// Next run of contiguous bytes of the wanted bitstream, at most max. Returns NULL on error
static uint8_t *get_fpga_stream_run(uint32_t max, uint32_t *len, lz4_streamp_t compressed_fpga_stream, uint8_t *output_buffer) {
    // refills as needed and takes the first byte
    if (get_from_fpga_stream(compressed_fpga_stream, output_buffer) < 0) {
        return NULL;
    }

    uint8_t *run = compressed_fpga_stream->cursor - 1;
    uint32_t n = MIN(max, (uint32_t)(compressed_fpga_stream->end - run));
    compressed_fpga_stream->cursor = run + n;
    *len = n;
    return run;
}

//----------------------------------------------------------------------------
// Initialize decompression of the respective (HF or LF) FPGA stream
//----------------------------------------------------------------------------
static bool reset_fpga_stream(uint32_t slot, lz4_streamp_t compressed_fpga_stream, uint8_t *output_buffer) {
    // fpga_all.bit.z: uint32 count, uint32 offset[count], then one LZ4 stream per bitstream
    const uint8_t *all = (const uint8_t *)_binary_obj_fpga_all_bit_z_start;
    uint32_t all_len = (uint32_t)_binary_obj_fpga_all_bit_z_end - (uint32_t)_binary_obj_fpga_all_bit_z_start;
    uint32_t count, start, end = all_len;
    if (all_len < sizeof(count)) {
        return false;
    }
    memcpy(&count, all, sizeof(uint32_t));
    if (count != (uint32_t)g_fpga_bitstream_num) {
        Dbprintf("FPGA image holds %u bitstreams, version table %d", (unsigned int)count, g_fpga_bitstream_num);
        return false;
    }

    if (slot >= count || count > (all_len - sizeof(count)) / sizeof(start)) {
        return false;
    }
    memcpy(&start, all + (1 + slot) * sizeof(uint32_t), sizeof(uint32_t));
    if (slot + 1 < count) {
        memcpy(&end, all + (2 + slot) * sizeof(uint32_t), sizeof(uint32_t));
    }
    if (start < (count + 1) * sizeof(uint32_t) || start >= end || end > all_len) {
        return false;
    }

    // initialize z_stream structure for inflate:
    compressed_fpga_stream->next_in = (char *)all + start;
    compressed_fpga_stream->avail_in = (int)(end - start);

    int res = LZ4_setStreamDecode(compressed_fpga_stream->lz4StreamDecode, NULL, 0);
    if (res == 0)
        return false;

    compressed_fpga_stream->cursor = compressed_fpga_stream->end = output_buffer;

    // Check for a valid .bit file (starts with bitparse_fixed_header)
    for (size_t i = 0; i < FPGA_BITSTREAM_FIXED_HEADER_SIZE; i++) {
        if (get_from_fpga_stream(compressed_fpga_stream, output_buffer) != bitparse_fixed_header[i]) {
            return false;
        }
    }
    return true;
}

// runs from RAM, flash wait states would dominate the bit-bang
static void RAMFUNC DownloadFPGA_run(const uint8_t *data, uint32_t len) {
#define SEND_BIT(x) { if(w & (1<<x) ) Gpio_FPGA_DIN_High(); else Gpio_FPGA_DIN_Low(); Gpio_FPGA_CCLK_High(); Gpio_FPGA_CCLK_Low(); }
    while (len--) {
        uint8_t w = *data++;
        SEND_BIT(7);
        SEND_BIT(6);
        SEND_BIT(5);
        SEND_BIT(4);
        SEND_BIT(3);
        SEND_BIT(2);
        SEND_BIT(1);
        SEND_BIT(0);
    }
}

static bool FpgaDownloadBegin(void) {
    int i = 0;
    static bool fpga_powered = false;  // FPGA power is never switched off again

#if !defined XC3 && !defined PM5
    gpio_fpga_on_setup();
    Gpio_FPGA_ON_High(); // ensure everything is powered on
#endif

    if (fpga_powered == false) {
        SpinDelay(50);
        fpga_powered = true;
    }

    LED_D_ON();

    // setup initial logic state
    Gpio_FPGA_NPROGRAM_High();
    Gpio_FPGA_CCLK_Low();
    Gpio_FPGA_DIN_Low();

    // setup gpio function
    gpio_fpga_download_setup();

#if defined XC3
    // ICopyX(3S100E) M2 & M3 OUTPUT HIGH, for 'Slave Serial' mode select.
    Gpio_FPGA_XC3_M1_High();
    Gpio_FPGA_XC3_M2_High();
#endif

    // Invalidate the previous image when entering configuration mode.
    FpgaResetBitstream();
    Gpio_FPGA_NPROGRAM_Low();
    SpinDelay(1);
    Gpio_FPGA_NPROGRAM_High();

    i = 100000;
    // wait for FPGA ready to accept data signal
    while ((i) && (!Gpio_FPGA_NINIT_Read())) {
        i--;
    }

#if defined XC3
    // ICopyX(3S100E) M2 & M3 return to SPI peripheral
    Gpio_FPGA_XC3_M1_Low();
    Gpio_FPGA_XC3_M2_Low();
    AT91C_BASE_PIOA->PIO_PDR = GPIO_SPCK | GPIO_MOSI;
#endif

    return i != 0;
}

static bool FpgaDownloadFinish(void) {
    // continue to clock FPGA until ready signal goes high
    int i = 100000;
    while (!Gpio_FPGA_DONE_Read()) {
        if (i == 0) {
            return false;
        }
        Gpio_FPGA_CCLK_High();
        Gpio_FPGA_CCLK_Low();
        i--;
    }
    if (!Gpio_FPGA_NINIT_Read()) {
        return false;
    }
    LED_D_OFF();
    return true;
}

static bool DownloadFPGA(uint32_t FpgaImageLen, lz4_streamp_t compressed_fpga_stream, uint8_t *output_buffer) {
    if (!FpgaDownloadBegin()) {
        goto fail;
    }
    while (FpgaImageLen > 0) {
        uint32_t n = 0;
        uint8_t *run = get_fpga_stream_run(FpgaImageLen, &n, compressed_fpga_stream, output_buffer);
        if (run == NULL) {
            Dbprintf("Error during FpgaDownload");
            goto fail;
        }
        DownloadFPGA_run(run, n);
        if (!Gpio_FPGA_NINIT_Read()) {
            goto fail;
        }
        FpgaImageLen -= n;
    }
    // Section e must consume the remainder of this bitstream.
    if (compressed_fpga_stream->cursor != compressed_fpga_stream->end || compressed_fpga_stream->avail_in) {
        goto fail;
    }

    if (FpgaDownloadFinish()) {
        return true;
    }
fail:
    Gpio_FPGA_NPROGRAM_Low();
    // crude error indicator, leave both red LEDs on and return
    LED_C_ON();
    LED_D_ON();
    return false;
}

/* Simple Xilinx .bit parser. The file starts with the fixed opaque byte sequence
 * 00 09 0f f0 0f f0 0f f0 0f f0 00 00 01
 * After that the format is 1 byte section type (ASCII character), 2 byte length
 * (big endian), <length> bytes content. Except for section 'e' which has 4 bytes
 * length.
 */
static uint32_t bitparse_payload_length(lz4_streamp_t stream, uint8_t *output_buffer) {
#define MAX_FPGA_BIT_STREAM_HEADER_SEARCH 100  // maximum number of bytes to search for the requested section

    uint32_t numbytes = 0;
    while (numbytes < MAX_FPGA_BIT_STREAM_HEADER_SEARCH) {
        int section = get_from_fpga_stream(stream, output_buffer);
        if (section < 'a' || section > 'e') {
            return 0;
        }
        uint32_t length = 0;
        int width = section == 'e' ? 4 : 2;
        for (int i = 0; i < width; i++) {
            int byte = get_from_fpga_stream(stream, output_buffer);
            if (byte < 0) {
                return 0;
            }
            length = (length << 8) | (uint8_t)byte;
        }
        if (section == 'e') {
            return length <= FPGA_CONFIG_SIZE ? length : 0;
        }
        if (length > 64) {
            return 0;
        }
        numbytes += 3 + length;
        for (uint32_t i = 0; i < length; i++) {
            if (get_from_fpga_stream(stream, output_buffer) < 0) {
                return 0;
            }
        }
    }
    return 0;
}

//----------------------------------------------------------------------------
// Change FPGA image status, if image loaded.
// bitstream_target is your new fpga image version
// return true if can change.
// return false if image is unloaded.
//----------------------------------------------------------------------------
#if defined XC3 || defined PM5
static bool FpgaConfCurrentMode(int bitstream_target) {
#ifdef FPGA_ON_DEMAND
    if (downloaded_bitstream == FPGA_BITSTREAM_CUSTOM) {
        return false;
    }
#endif
    // fpga "XC3S100E" image is merged. If fpga image is no init, We need load hf_lf_allinone.bit.
    if (downloaded_bitstream != FPGA_BITSTREAM_UNKNOWN) {
        // gpio function setup
        gpio_fpga_switch_setup();

        // try to turn off antenna
        FpgaWriteConfWord(FPGA_MAJOR_MODE_OFF);

        if (bitstream_target == FPGA_BITSTREAM_LF) {
            Gpio_FPGA_SWITCH_Low();
        } else {
            Gpio_FPGA_SWITCH_High();
        }
        // update downloaded_bitstream
        downloaded_bitstream = bitstream_target;
        // turn off antenna
        FpgaWriteConfWord(FPGA_MAJOR_MODE_OFF);
        return true;
    }
    return false;
}
#endif

// Publish the logical role only after DONE, regardless of the image source.
static void activate_fpga(int target) {
    downloaded_bitstream = target;
#ifdef FPGA_ON_DEMAND
    if (target == FPGA_BITSTREAM_CUSTOM) {
        return; // Arbitrary files need not implement PM3 SPI commands.
    }
#endif
#ifdef XC3
    FpgaConfCurrentMode(target);
#endif
    FpgaWriteConfWord(FPGA_MAJOR_MODE_OFF);
}

//----------------------------------------------------------------------------
// Check which FPGA image is currently loaded (if any). If necessary
// decompress and load the correct (HF or LF) image to the FPGA
//----------------------------------------------------------------------------
static bool FpgaDownloadAndGoEx(int bitstream_target, bool keep_em) {
    int idx = bitstream_target_to_index(bitstream_target);
#ifdef FPGA_ON_DEMAND
    if (pending_target || bitstream_target < FPGA_BITSTREAM_MIN || bitstream_target > FPGA_BITSTREAM_MAX) {
        return false;
    }
#else
    if (idx < 0) {
        return false;
    }
#endif

    // check whether or not the bitstream is already loaded
    if (FpgaGetCurrent() == bitstream_target) {
        FpgaEnableTracing();
        return true;
    }

    // a field kept on by an earlier command ends here
    if (g_hf_field_active || g_hf_field_timeout_active) {
        hf_field_off();
    }

#if defined PM5
    // The FPGA of PM5 comes with built-in FLASH, so there is no need to download it at startup anymore.
    downloaded_bitstream = bitstream_target; // FpgaConfCurrentMode() requires downloading for the first time, but we skipped it.
    return FpgaConfCurrentMode(bitstream_target);
#endif

#if defined XC3
    // If we can change image version
    // direct return.
    if (FpgaConfCurrentMode(bitstream_target)) {
        return true;
    }
#endif

#ifdef FPGA_ON_DEMAND
    if (idx < 0) {
        if (g_fpga_transfer == NULL) {
            return false;
        }
        send_wtx(FPGA_LOAD_WAIT_TIME);
        return request_fpga(bitstream_target, g_fpga_transfer);
    }
#endif

    // Send waiting time extension request as this will take a while
    send_wtx(FPGA_LOAD_WAIT_TIME);

    bool verbose = (g_dbglevel > 3);

    // make sure that we have enough memory to decompress
    if (keep_em) {
        BigBuf_free_keep_EM();
        BigBuf_Clear_keep_EM();
    } else {
        BigBuf_free();
        BigBuf_Clear_ext(verbose);
    }

    lz4_stream_t compressed_fpga_stream;
    LZ4_streamDecode_t lz4StreamDecode_body = {{ 0 }};
    compressed_fpga_stream.lz4StreamDecode = &lz4StreamDecode_body;
    uint8_t *output_buffer = BigBuf_calloc(FPGA_RING_BUFFER_BYTES);
    if (output_buffer == NULL) {
        Dbprintf(_RED_("Not enough memory to decompress FPGA image") " ( " _RED_("%d bytes") " )", FPGA_RING_BUFFER_BYTES);
        return false;
    }

    bool loaded = false;
    if (reset_fpga_stream(idx, &compressed_fpga_stream, output_buffer)) {
        uint32_t length = bitparse_payload_length(&compressed_fpga_stream, output_buffer);
        loaded = length && DownloadFPGA(length, &compressed_fpga_stream, output_buffer);
    } else {
        Dbprintf(_RED_("reset_fpga_stream failed"));
    }

    if (loaded) {
        activate_fpga(bitstream_target);
    }

    // Return the ring buffer to BigBuf on both success and failure.
    if (keep_em) {
        BigBuf_free_keep_EM();
        BigBuf_Clear_keep_EM();
    } else {
        BigBuf_free();
        BigBuf_Clear_ext(false);
    }
    return loaded;
}

bool FpgaDownloadAndGo(int bitstream_target) {
    return FpgaDownloadAndGoEx(bitstream_target, false);
}

bool FpgaDownloadAndGo_keep_EM(int bitstream_target) {
    return FpgaDownloadAndGoEx(bitstream_target, true);
}

//----------------------------------------------------------------------------
// Which FPGA bitstream has been downloaded currently.
//----------------------------------------------------------------------------
int FpgaGetCurrent(void) {
#ifndef PM5
    if (downloaded_bitstream != FPGA_BITSTREAM_UNKNOWN && !Gpio_FPGA_DONE_Read()) {
        FpgaResetBitstream();
    }
#endif
    return downloaded_bitstream;
}

void FpgaResetBitstream(void) {
#ifdef FPGA_ON_DEMAND
    requested_from_client = false;
    loaded_from_client = false;
    pending_target = FPGA_BITSTREAM_UNKNOWN;
    received = 0;
#endif
    downloaded_bitstream = FPGA_BITSTREAM_UNKNOWN;
}

//----------------------------------------------------------------------------
// The information of the bitstream of the FPGA that has been downloaded currently.
//----------------------------------------------------------------------------
const char *FpgaGetCurrentVersionString(void) {
    int idx = bitstream_target_to_index(FpgaGetCurrent());
#ifdef FPGA_ON_DEMAND
    if (loaded_from_client) {
        return "Volatile image (hw fpga status)";
    }
#endif
    return idx < 0 ? "Unknown" : g_fpga_version_information[idx].versionString;
}

#ifdef FPGA_ON_DEMAND
bool FpgaHasEmbedded(int target) {
    return bitstream_target_to_index(target) >= 0;
}

// The client sends the Xilinx payload only. The target is known before NPROGRAM.
static void pm3_prepare(void) {
    AT91C_BASE_PDC_SSC->PDC_PTCR = AT91C_PDC_RXTDIS | AT91C_PDC_TXTDIS;
    FpgaSetup24MHzClk();
    FpgaResetComInterface();
    FpgaResetBitstream();
    g_hf_field_active = false;
    g_hf_field_timeout_active = false;
}

void FpgaPm3Status(fpga_pm3_status_t *status) {
    bool done = Gpio_FPGA_DONE_Read();
    if (!done && downloaded_bitstream != FPGA_BITSTREAM_UNKNOWN) {
        FpgaResetBitstream();
    }
    *status = (fpga_pm3_status_t) {
        .version = FPGA_PM3_VERSION,
        .active = downloaded_bitstream,
        .flags = FPGA_PM3_ON_DEMAND | (done ? FPGA_PM3_DONE : 0) |
                 (loaded_from_client ? FPGA_PM3_VOLATILE : 0) | (requested_from_client ? FPGA_PM3_REQUESTED : 0),
        .pending = pending_target,
        .received = received,
    };
    // A single iCopy-X image serves all logical roles.
    for (int role = FPGA_BITSTREAM_MIN; role <= FPGA_BITSTREAM_MAX; ++role) {
        if (FpgaHasEmbedded(role)) {
            status->available |= 1u << role;
        }
    }
}

void FpgaPm3Abort(void) {
    if (pending_target) {
        FpgaPm3Off();
    }
}

void FpgaPm3Off(void) {
    // An unfinished or custom image cannot be assumed to speak the standard SPI protocol.
    if (pending_target || loaded_from_client) {
        Gpio_FPGA_NPROGRAM_Low();
        LED_D_OFF();
    } else {
        FpgaWriteConfWord(FPGA_MAJOR_MODE_OFF);
    }
    FpgaResetBitstream();
}

int FpgaPm3Start(uint8_t target, uint32_t length) {
    if (target < FPGA_BITSTREAM_MIN || (target > FPGA_BITSTREAM_MAX && target != FPGA_BITSTREAM_CUSTOM) ||
            length != FPGA_PAYLOAD_SIZE) {
        return PM3_EINVARG;
    }
    if (pending_target) {
        return PM3_EOPABORTED;
    }
    pm3_prepare();
    if (!FpgaDownloadBegin()) {
        Gpio_FPGA_NPROGRAM_Low();
        LED_D_OFF();
        return PM3_EIO;
    }
    transfer_usb = g_reply_via_usb;
    transfer_fpc = g_reply_via_fpc;
    pending_target = target;
    return PM3_SUCCESS;
}

int FpgaPm3Write(uint32_t offset, const uint8_t *data, size_t length) {
    if (!pending_target || offset != received || !length || length > FPGA_PAYLOAD_SIZE - received) {
        return PM3_EINVARG;
    }
    if (!same_transport()) {
        return PM3_EOPABORTED;
    }
    DownloadFPGA_run(data, length);
    if (!Gpio_FPGA_NINIT_Read()) {
        FpgaPm3Abort();
        return PM3_EIO;
    }
    received += length;
    return PM3_SUCCESS;
}

int FpgaPm3Finish(void) {
    if (!pending_target || received != FPGA_PAYLOAD_SIZE) {
        return PM3_EINVARG;
    }
    if (!same_transport()) {
        return PM3_EOPABORTED;
    }
    if (!FpgaDownloadFinish()) {
        FpgaPm3Abort();
        return PM3_EIO;
    }
    activate_fpga(pending_target);
    loaded_from_client = true;
    pending_target = FPGA_BITSTREAM_UNKNOWN;
    received = 0;
    return PM3_SUCCESS;
}

int FpgaPm3Restore(uint8_t target) {
    if (!FpgaHasEmbedded(target)) {
        return PM3_EINVARG;
    }
    if (pending_target) {
        return PM3_EOPABORTED;
    }
    // Force the embedded copy even when the resident upload has the same target.
    pm3_prepare();
    if (!FpgaDownloadAndGo_keep_EM(target)) {
        Gpio_FPGA_NPROGRAM_Low();
        return PM3_EIO;
    }
    return PM3_SUCCESS;
}
#endif
