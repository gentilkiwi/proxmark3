#include "fileutils.h"
#include "cmdparser.h"      // command_t
#include "cliparser.h"
#include "comms.h"
#include "cmdfpga.h"
#include "ui.h"
#include "util_posix.h" // msclock
#include "commonutil.h" // bytes_to_num
#include "pm3_cmd.h"
#ifdef FPGA_ON_DEMAND
#include "fpga.h"
#include "fpga_pm3_data.h"
#endif

static int CmdHelp(const char *Cmd);

static int CmdFpgaUpgrade(const char *Cmd) {
    CLIParserContext *ctx;
    CLIParserInit(&ctx, "pm5 fpga upgrade",
                  "Upgrade PM5 FPGA firmware",
                  "pm5 fpga upgrade -f fpga_pm5.bin\n"
                  "pm5 fpga upgrade -f fpga_pm5.bin -s   -> load into SRAM only, for testing. A power cycle reverts"
                 );

    void *argtable[] = {
        arg_param_begin,
        arg_str1("f", "file", "<fn>", "Specify firmware file name, suffix optional"),
        arg_lit0("s", "sram", "load into SRAM instead of flash ( developers )"),
        arg_param_end
    };
    CLIExecWithReturn(ctx, Cmd, argtable, true);

    int fnlen = 0;
    char filename[FILE_PATH_SIZE] = {0};
    CLIParamStrToBuf(arg_get_str(ctx, 1), (uint8_t *)filename, FILE_PATH_SIZE, &fnlen);

    bool sram_mode = arg_get_lit(ctx, 2);
    CLIParserFree(ctx);

    int res = pm5_fpga_upgrade(filename, sram_mode);
    if ((res == PM3_SUCCESS) && (sram_mode == false)) {
        PrintAndLogEx(HINT, "Hint: Run `" _YELLOW_("hw version") "` to validate the FPGA usercode");
    }
    return res;
}

int pm5_fpga_upgrade(const char *filename, bool sram_mode) {

    if ((! sram_mode) && (! IfFpgaFlash())) {
        PrintAndLogEx(WARNING, "This device does not support FPGA flash upgrade");
        return PM3_ENOTIMPL;
    }

    PrintAndLogEx(INFO, "firmware file       " _YELLOW_("%s"), filename);

    // Load the file content into data buffer
    uint8_t *data = NULL;
    size_t datalen = 0;
    int res = loadFile_safe(filename, ".bin", (void **)&data, &datalen);
    if (res != PM3_SUCCESS) {
        free(data);
        return PM3_EFILE;
    }

    char sha512filename[FILE_PATH_SIZE] = {'\0'};
    if (getFileSHA512Path(filename, sha512filename, sizeof(sha512filename)) == false) {
        free(data);
        return PM3_EFILE;
    }

    res = checkFileSHA512(sha512filename, data, datalen);
    if (res != PM3_SUCCESS) {
        free(data);
        return res;
    }

    fpga_config_start_t params;
    params.sram_mode = sram_mode;
    params.file_length = datalen;

    PacketResponseNG resp;
    PrintAndLogEx(INFO, _GREEN_("Don't turn off your PM5!"));
    PrintAndLogEx(SUCCESS, "FPGA firmware uploading to PM5 " _YELLOW_("%s") "...", sram_mode ? "SRAM" : "flash");

    // Start fpga config by mode
    uint64_t t_start = msclock();
    SendCommandNG(CMD_FPGA_BITSTREAM_CONFIG_START, (uint8_t *)&params, sizeof(params));
    // Wait for response before sending data
    if (WaitForResponseTimeout(CMD_FPGA_BITSTREAM_CONFIG_START, &resp, 15000) == false) {
        PrintAndLogEx(WARNING, "start config for fpga timeout while waiting for reply");
        free(data);
        return PM3_ETIMEOUT;
    }
    if (resp.status == PM3_ENOTIMPL) {
        PrintAndLogEx(ERR, "Feature not implemented");
        free(data);
        return resp.status;
    }
    if (resp.status != PM3_SUCCESS) {
        PrintAndLogEx(ERR, "Failed to start FPGA upgrade: %d", resp.status);
        free(data);
        return resp.status;
    }

    // Start to send data in chunks
    size_t offset = 0;
    while (offset < datalen) {
        size_t chunk_size = (datalen - offset) > g_conn.max_cmd_data_size ? g_conn.max_cmd_data_size : (datalen - offset);
        SendCommandNG(CMD_FPGA_BITSTREAM_CONFIG_WRITE, data + offset, chunk_size);
        // Wait for response before sending next chunk
        if (WaitForResponseTimeout(CMD_FPGA_BITSTREAM_CONFIG_WRITE, &resp, 5000) == false) {
            PrintAndLogEx(WARNING, "transfer data for fpga timeout while waiting for reply");
            free(data);
            return PM3_ETIMEOUT;
        }
        if (resp.status != PM3_SUCCESS) {
            PrintAndLogEx(ERR, "Failed to transfer FPGA firmware: %d", resp.status);
            free(data);
            return resp.status;
        }
        offset += chunk_size;
        // Print progress
        PrintAndLogEx(INPLACE, "%zu bytes sent ( " _YELLOW_("%.0f") "%% )", offset, (offset / (float)datalen) * 100);
    }
    PrintAndLogEx(NORMAL, "");
    PrintAndLogEx(SUCCESS, "FPGA firmware updating...");

    // Stop fpga config
    SendCommandNG(CMD_FPGA_BITSTREAM_CONFIG_FINISH, NULL, 0);
    if (WaitForResponseTimeout(CMD_FPGA_BITSTREAM_CONFIG_FINISH, &resp, 5000) == false) {
        PrintAndLogEx(WARNING, "stop config for fpga timeout while waiting for reply");
        free(data);
        return PM3_ETIMEOUT;
    }
    if (resp.status != PM3_SUCCESS) {
        PrintAndLogEx(FAILED, "FPGA firmware upgrade " _RED_("failed") " ( %d )", resp.status);
        free(data);
        return resp.status;
    }

    uint64_t elapsed_ms = msclock() - t_start;
    PrintAndLogEx(SUCCESS, "FPGA firmware upgrade " _GREEN_("successful") " ( " _YELLOW_("%.1f") " s )", (float)elapsed_ms / 1000.0f);
    if (sram_mode) {
        PrintAndLogEx(INFO, "Loaded into SRAM only, a power cycle returns to the image in flash");
    }
    free(data);
    return PM3_SUCCESS;
}

static int CmdFpgaSetPowerPWM(const char *Cmd) {
    CLIParserContext *ctx;
    CLIParserInit(&ctx, "pm5 fpga pwrpwm",
                  "Set the proportion of low levels of PWM output from FPGA for controlling driver voltage.",
                  "pm5 fpga pwrpwm -c 1000                    -> Set pwm low-level count to 1000 for HF driver power.\n"
                  "pm5 fpga pwrpwm -c 1000 -l                 -> Set pwm low-level count to 1000 for LF driver power.\n");

    void *argtable[] = {
        arg_param_begin,
        arg_lit0("l", "lf", "Set the driver voltage for LF. When not specified as LF, default setting for HF."),
        arg_int0("c", "count", "<int>", "PWM output low level counting used to control the voltage of the driver. "
                 "The larger the value, the higher the voltage; "
                 "the smaller the value, the lower the voltage."),
        arg_param_end
    };
    CLIExecWithReturn(ctx, Cmd, argtable, false);

    // Is setting for lf?
    bool is_lf = arg_get_lit(ctx, 1);
    // the count of low levels of pwm output
    int count = arg_get_int_def(ctx, 2, 1000);

    CLIParserFree(ctx);

    // TODO DXL check response result is required

    if (count < 0 || count > 4095) {
        PrintAndLogEx(ERR, "Invalid count value: %d. It should be between 0 and 4095.", count);
        return PM3_EINVARG;
    }

    pm5_pwr_pwm_t params = {
        .is_lf = is_lf,
        .count = count,
    };

    // Start fpga config by mode
    PacketResponseNG resp;
    SendCommandNG(CMD_PM5_FPGA_SET_PWR_PWM_LOW_COUNT, (uint8_t *)&params, sizeof(params));
    PrintAndLogEx(INFO, "PWM value: " _YELLOW_("%d") ", for %s", count, is_lf ? "LF driver" : "HF driver");

    // Wait for response before sending data
    if (WaitForResponseTimeout(CMD_PM5_FPGA_SET_PWR_PWM_LOW_COUNT, &resp, 15000) == false) {
        PrintAndLogEx(WARNING, "set power pwm for fpga timeout while waiting for reply");
        return PM3_ETIMEOUT;
    }

    PrintAndLogEx(SUCCESS, "Set PWM to FPGA for driver power control complete!");
    return PM3_SUCCESS;
}

// Usercode of the PM5 FPGA image in client/resources, from its last usercode (0x0A) command
bool pm5_fpga_image_usercode(uint32_t *usercode) {

    char *path = NULL;
    if (searchFile(&path, RESOURCES_SUBDIR, "fpga_pm5", ".bin", true) != PM3_SUCCESS) {
        return false;
    }

    uint8_t *data = NULL;
    size_t datalen = 0;
    int res = loadFile_safeEx(path, "", (void **)&data, &datalen, false);
    free(path);
    if (res != PM3_SUCCESS) {
        return false;
    }

    // it sits in the short trailer of the bitstream
    bool found = false;
    size_t start = (datalen > 64) ? datalen - 64 : 0;
    for (size_t i = start; i + 8 <= datalen; i++) {
        if (data[i] == 0x0A && data[i + 1] == 0x00 && data[i + 2] == 0x00 && data[i + 3] == 0x00) {
            *usercode = (uint32_t)bytes_to_num(data + i + 4, 4);
            found = true;
        }
    }
    free(data);
    return found;
}

// Usercode of the running FPGA image, from the "Usercode..." line of the version string
static bool pm5_fpga_running_usercode(uint32_t *usercode) {
    PacketResponseNG resp;
    clearCommandBuffer();
    SendCommandNG(CMD_VERSION, NULL, 0);
    if (WaitForResponseTimeout(CMD_VERSION, &resp, 1000) == false) {
        return false;
    }

    struct p {
        uint32_t id;
        uint32_t section_size;
        uint32_t versionstr_len;
        char versionstr[PM3_CMD_DATA_SIZE - 12];
    } PACKED;
    struct p *payload = (struct p *)&resp.data.asBytes;
    payload->versionstr[sizeof(payload->versionstr) - 1] = '\0';

    const char *uc = strstr(payload->versionstr, "Usercode... ");
    unsigned int value = 0;
    if ((uc == NULL) || (sscanf(uc + 12, "0x%08X", &value) != 1)) {
        return false;
    }
    *usercode = value;
    return true;
}

// Upgrade the FPGA flash when the running usercode differs from fpga_pm5.bin in client/resources
int pm5_fpga_upgrade_if_outdated(void) {

    uint32_t image = 0;
    if (pm5_fpga_image_usercode(&image) == false) {
        PrintAndLogEx(WARNING, "No " _YELLOW_("fpga_pm5.bin") " in client/resources, FPGA not checked");
        return PM3_EFILE;
    }

    uint32_t running = 0;
    bool known = pm5_fpga_running_usercode(&running);
    if (known && (running == image)) {
        PrintAndLogEx(SUCCESS, "FPGA usercode 0x%08X ( " _GREEN_("ok") " )", running);
        return PM3_SUCCESS;
    }

    if (known) {
        PrintAndLogEx(INFO, "FPGA usercode 0x%08X ( " _RED_("outdated") " ), image 0x%08X", running, image);
    } else {
        PrintAndLogEx(INFO, "FPGA usercode unknown, image 0x%08X", image);
    }

    int res = pm5_fpga_upgrade("fpga_pm5", false);
    if (res != PM3_SUCCESS) {
        return res;
    }

    if ((pm5_fpga_running_usercode(&running) == false) || (running != image)) {
        PrintAndLogEx(WARNING, "FPGA usercode does not match the image after the upgrade");
        return PM3_EFAILED;
    }
    PrintAndLogEx(SUCCESS, "FPGA usercode 0x%08X ( " _GREEN_("ok") " )", running);
    return PM3_SUCCESS;
}

static command_t CommandTable[] = {
    {"help",          CmdHelp,               AlwaysAvailable,  "This help"},
    {"-------------", CmdHelp,               AlwaysAvailable,  "----------------------- " _CYAN_("Operation") " -----------------------"},
    {"pwrpwm",        CmdFpgaSetPowerPWM,    IfPm5,            "Adjust the input voltage of the driver through FPGA."},
    {"upgrade",       CmdFpgaUpgrade,        IfPm5,            "Upgrade PM5 FPGA firmware"},
    {NULL, NULL, NULL, NULL}
};

static int CmdHelp(const char *Cmd) {
    (void)Cmd; // Cmd is not used so far
    CmdsHelp(CommandTable);
    return PM3_SUCCESS;
}

int CmdFPGA(const char *Cmd) {
    clearCommandBuffer();
    return CmdsParse(CommandTable, Cmd);
}

#ifdef FPGA_ON_DEMAND
static const char *const pm3_targets[FPGA_CONFIG_COUNT] = {
    [FPGA_BITSTREAM_UNKNOWN] = "unknown",
    [FPGA_BITSTREAM_LF] = "lf",
    [FPGA_BITSTREAM_HF] = "hf",
    [FPGA_BITSTREAM_HF_FELICA] = "felica",
    [FPGA_BITSTREAM_HF_15] = "hf_15",
    [FPGA_BITSTREAM_CUSTOM] = "custom",
};

typedef struct {
    const char *design;
    const uint8_t *file;
    size_t size;
} pm3_image_t;

typedef struct {
    const char *type;
    uint32_t payload_size;
    bool merged;
    pm3_image_t images[FPGA_BITSTREAM_MAX + 1];
} pm3_part_t;

// The firmware advertises FPGA_TYPE during the normal capabilities handshake.
static const pm3_part_t *pm3_part(void) {
    if (!IfPm3Present() || IfPm5() || !g_pm3_capabilities.fpga_on_demand) {
        return NULL;
    }
#define IMAGE(name) { #name ".ncd", name, sizeof(name) }
    static const pm3_part_t parts[] = {
        { FPGA_TYPE_XC2S30, FPGA_PAYLOAD_XC2S30, false, {
                [FPGA_BITSTREAM_LF] = IMAGE(fpga_pm3_lf),
                [FPGA_BITSTREAM_HF] = IMAGE(fpga_pm3_hf),
                [FPGA_BITSTREAM_HF_FELICA] = IMAGE(fpga_pm3_felica),
                [FPGA_BITSTREAM_HF_15] = IMAGE(fpga_pm3_hf_15),
            }
        },
        { FPGA_TYPE_XC2S50, FPGA_PAYLOAD_XC2S50, false, {
                [FPGA_BITSTREAM_LF] = IMAGE(fpga_pm3_ult_lf),
                [FPGA_BITSTREAM_HF] = IMAGE(fpga_pm3_ult_hf),
                [FPGA_BITSTREAM_HF_FELICA] = IMAGE(fpga_pm3_ult_felica),
                [FPGA_BITSTREAM_HF_15] = IMAGE(fpga_pm3_ult_hf_15),
            }
        },
        { FPGA_TYPE_XC3S100E, FPGA_PAYLOAD_XC3S100E, true, {
                [FPGA_BITSTREAM_HF] = IMAGE(fpga_icopyx_hf),
            }
        },
    };
#undef IMAGE
    for (size_t i = 0; i < ARRAYLEN(parts); i++) {
        if (strncmp(g_pm3_capabilities.fpga_type, parts[i].type, sizeof(g_pm3_capabilities.fpga_type)) == 0) {
            return &parts[i];
        }
    }
    return NULL;
}

// Validate the complete Xilinx container before sending section e.
static const uint8_t *pm3_bitstream(const pm3_part_t *part, const uint8_t *file, size_t length, uint8_t *target) {
    static const uint8_t sync[] = {0xff, 0xff, 0xff, 0xff, 0xaa, 0x99, 0x55, 0x66};
    size_t pos = sizeof(bitparse_fixed_header);
    if (!file || length < pos || memcmp(file, bitparse_fixed_header, pos)) {
        return NULL;
    }

    *target = FPGA_BITSTREAM_CUSTOM;
    for (unsigned tag = 'a'; tag <= 'e'; tag++) {
        size_t width = tag == 'e' ? 4 : 2;
        if (length - pos < width + 1 || file[pos++] != tag) {
            return NULL;
        }
        size_t size = bytes_to_num(file + pos, width);
        pos += width;
        if (!size || size > length - pos) {
            return NULL;
        }
        const uint8_t *data = file + pos;
        if (tag == 'e') {
            if (size != part->payload_size || size != length - pos || memcmp(data, sync, sizeof(sync))) {
                return NULL;
            }
            return data;
        }
        if (size < 2 || data[size - 1] || memchr(data, 0, size - 1)) {
            return NULL;
        }
        if (tag == 'a') {
            for (uint8_t i = FPGA_BITSTREAM_MIN; i <= FPGA_BITSTREAM_MAX; i++) {
                const char *design = part->images[i].design;
                if (design && strcmp((const char *)data, design) == 0) {
                    *target = i;
                    break;
                }
            }
        }
        if (tag == 'b' && strcmp((const char *)data, part->type)) {
            return NULL;
        }
        pos += size;
    }
    return NULL;
}

// The device can request a role, never a local path.
const uint8_t *pm3_fpga_payload(uint8_t target, size_t *length) {
    const pm3_part_t *part = pm3_part();
    if (!part || target < FPGA_BITSTREAM_MIN || target > FPGA_BITSTREAM_MAX) {
        return NULL;
    }
    if (part->merged) {
        target = FPGA_BITSTREAM_HF;
    }
    const pm3_image_t *image = &part->images[target];
    uint8_t role;
    const uint8_t *payload = pm3_bitstream(part, image->file, image->size, &role);
    if (!payload || role != target) {
        return NULL;
    }
    *length = part->payload_size;
    return payload;
}

bool IfPm3FpgaOnDemand(void) {
    return pm3_part() != NULL;
}

// The PM3 STATUS handshake must succeed before any PM5-shared command ID is used.
static int pm3_request(uint16_t cmd, uint8_t *data, size_t length, fpga_pm3_status_t *state) {
    PacketResponseNG resp;
    clearCommandBuffer();
    SendCommandNG(cmd, data, length);
    if (!WaitForResponseTimeoutNoExtend(cmd, &resp, 2000)) {
        return PM3_ETIMEOUT;
    }
    if (!resp.ng) {
        return PM3_EWRONGANSWER;
    }
    if (resp.status != PM3_SUCCESS) {
        return resp.status;
    }
    if (resp.length != (state ? sizeof(*state) : 0)) {
        return PM3_EWRONGANSWER;
    }
    if (state) {
        memcpy(state, resp.data.asBytes, sizeof(*state));
    }
    return PM3_SUCCESS;
}

// DONE can rise on the last WRITE, before FINISH publishes the active target.
static bool pm3_status_valid(const pm3_part_t *part, const fpga_pm3_status_t *state) {
    if (state->version != FPGA_PM3_VERSION ||
            (state->active > FPGA_BITSTREAM_MAX && state->active != FPGA_BITSTREAM_CUSTOM) ||
            (state->pending > FPGA_BITSTREAM_MAX && state->pending != FPGA_BITSTREAM_CUSTOM) ||
            state->received > part->payload_size ||
            (state->flags & ~(FPGA_PM3_DONE | FPGA_PM3_VOLATILE | FPGA_PM3_ON_DEMAND | FPGA_PM3_REQUESTED))) {
        return false;
    }
    if ((state->flags & FPGA_PM3_REQUESTED) && (!(state->flags & FPGA_PM3_VOLATILE) ||
            !(state->flags & FPGA_PM3_ON_DEMAND) || state->active == FPGA_BITSTREAM_CUSTOM)) {
        return false;
    }
    if (!state->pending && state->received) {
        return false;
    }
    if (!state->active) {
        return !(state->flags & FPGA_PM3_VOLATILE);
    }
    return !state->pending && (state->flags & FPGA_PM3_DONE) &&
           (state->active != FPGA_BITSTREAM_CUSTOM || (state->flags & FPGA_PM3_VOLATILE));
}

static int pm3_status(const pm3_part_t *part, fpga_pm3_status_t *state) {
    int res = pm3_request(CMD_FPGA_BITSTREAM_STATUS, NULL, 0, state);
    if (res == PM3_SUCCESS) {
        if (!pm3_status_valid(part, state)) {
            res = PM3_EWRONGANSWER;
        } else if (!(state->flags & FPGA_PM3_ON_DEMAND)) {
            res = PM3_ENOTIMPL;
        }
    }
    if (res != PM3_SUCCESS) {
        PrintAndLogEx(ERR, "Could not read FPGA status (error %d). Check firmware support.", res);
    }
    return res;
}

static int pm3_cancel_upload(void) {
    int res = pm3_request(CMD_FPGA_BITSTREAM_CONFIG_ABORT, NULL, 0, NULL);
    if (res != PM3_SUCCESS) {
        PrintAndLogEx(WARNING, "Could not clear the incomplete upload. Check 'hw fpga status'.");
    }
    return res;
}

static int pm3_upload(uint8_t target, const uint8_t *payload, uint32_t length) {
    uint8_t packet[512];
    size_t limit = MIN(sizeof(packet), g_conn.max_cmd_data_size);
    fpga_pm3_start_t start = {.version = FPGA_PM3_VERSION, .target = target, .file_length = length};
    int res = pm3_request(CMD_FPGA_BITSTREAM_CONFIG_START, (uint8_t *)&start, sizeof(start), NULL);
    if (res != PM3_SUCCESS && res != PM3_ETIMEOUT) {
        // A refused START may belong to another upload. Leave it intact.
        return res;
    }
    for (uint32_t at = 0; res == PM3_SUCCESS && at < length;) {
        size_t count = MIN(length - at, limit - sizeof(at));
        Uint4byteToMemLe(packet, at);
        memcpy(packet + sizeof(at), payload + at, count);
        res = pm3_request(CMD_FPGA_BITSTREAM_CONFIG_WRITE, packet, sizeof(at) + count, NULL);
        at += count;
    }
    if (res == PM3_SUCCESS) {
        res = pm3_request(CMD_FPGA_BITSTREAM_CONFIG_FINISH, NULL, 0, NULL);
    }
    if (res != PM3_SUCCESS && !IsCommunicationThreadDead()) {
        pm3_cancel_upload();
    }
    return res;
}

// Validate the replacement before discarding an unfinished configuration.
static int pm3_load(const pm3_part_t *part, uint8_t target, const uint8_t *payload) {
    fpga_pm3_status_t state;
    int res = pm3_status(part, &state);
    if (res != PM3_SUCCESS) {
        return res;
    }
    if (payload && g_conn.max_cmd_data_size < sizeof(fpga_pm3_start_t)) {
        return PM3_EINVARG;
    }
    if (!payload && !(state.available & (1u << target))) {
        PrintAndLogEx(ERR, "No internal %s image in this firmware", pm3_targets[target]);
        return PM3_EDEVNOTSUPP;
    }
    if (state.pending) {
        res = pm3_cancel_upload();
        if (res != PM3_SUCCESS) {
            return res;
        }
    }

    res = payload ? pm3_upload(target, payload, part->payload_size) :
          pm3_request(CMD_FPGA_BITSTREAM_RESTORE, &target, sizeof(target), NULL);
    if (res != PM3_SUCCESS) {
        return res;
    }
    // A valid active target already implies DONE high and no pending upload.
    res = pm3_status(part, &state);
    if (res == PM3_SUCCESS && (state.active != target ||
                               ((state.flags & FPGA_PM3_VOLATILE) != 0) != (payload != NULL))) {
        PrintAndLogEx(ERR, "FPGA did not confirm the requested image");
        return PM3_EWRONGANSWER;
    }
    return res;
}

static int CmdHwFpgaLoad(const char *Cmd) {
    CLIParserContext *ctx;
    CLIParserInit(&ctx, "hw fpga load", "Load a local Xilinx .bit file or reload an internal FPGA image. Choose exactly one source.\n"
                  "Other design names load as custom. Only use trusted files.\n"
                  "A new load restarts an incomplete transfer from the beginning.",
                  "hw fpga load --file fpga_pm3_lf.bit\nhw fpga load --internal lf\nhw fpga load -i hf");
    void *argtable[] = {
        arg_param_begin,
        arg_str0("fb", "file,bitstream", "<file.bit>", "Xilinx bitstream to load into volatile memory"),
        arg_str0("i", "internal", "<name>", "Reload a firmware image listed by 'hw fpga status'"),
        arg_param_end
    };
    CLIExecWithReturn(ctx, Cmd, argtable, false);
    struct arg_str *file = arg_get_str(ctx, 1);
    struct arg_str *internal = arg_get_str(ctx, 2);
    if (file->count + internal->count != 1) {
        CLIParserFree(ctx);
        PrintAndLogEx(ERR, "Choose exactly one of --file or --internal");
        return PM3_EINVARG;
    }

    const pm3_part_t *part = pm3_part();
    if (!part) {
        CLIParserFree(ctx);
        return PM3_EDEVNOTSUPP;
    }

    uint8_t target = FPGA_BITSTREAM_MIN;
    uint8_t *bit = NULL;
    const uint8_t *payload = NULL;
    if (file->count) {
        char filename[FILE_PATH_SIZE];
        int length;
        int res = CLIParamStrToBuf(file, (uint8_t *)filename, sizeof(filename), &length);
        CLIParserFree(ctx);
        if (res || !length) {
            return PM3_EINVARG;
        }
        size_t size = 0;
        res = loadFile_safe(filename, ".bit", (void **)&bit, &size);
        if (res != PM3_SUCCESS) {
            free(bit);
            return res;
        }
        payload = pm3_bitstream(part, bit, size, &target);
        if (!payload) {
            PrintAndLogEx(ERR, "Expected a complete .bit file for %s", part->type);
            free(bit);
            return PM3_EINVARG;
        }
    } else {
        while (target <= FPGA_BITSTREAM_MAX && strcasecmp(pm3_targets[target], internal->sval[0])) {
            target++;
        }
        CLIParserFree(ctx);
        if (target > FPGA_BITSTREAM_MAX) {
            PrintAndLogEx(ERR, "Unknown internal target. See 'hw fpga status'.");
            return PM3_EINVARG;
        }
    }
    int res = pm3_load(part, target, payload);
    if (res == PM3_SUCCESS) {
        PrintAndLogEx(SUCCESS, payload ? "Loaded %s into volatile FPGA memory" : "Loaded internal %s image",
                      pm3_targets[target]);
    } else {
        PrintAndLogEx(ERR, "FPGA load failed (error %d)", res);
    }
    free(bit);
    return res;
}

static int CmdHwFpgaStatus(const char *Cmd) {
    CLIParserContext *ctx;
    CLIParserInit(&ctx, "hw fpga status", "Show the active FPGA target, embedded images and any incomplete upload.", "hw fpga status");
    void *argtable[] = {arg_param_begin, arg_param_end};
    CLIExecWithReturn(ctx, Cmd, argtable, true);
    CLIParserFree(ctx);

    const pm3_part_t *part = pm3_part();
    if (!part) {
        return PM3_EDEVNOTSUPP;
    }
    fpga_pm3_status_t state;
    int res = pm3_status(part, &state);
    if (res != PM3_SUCCESS) {
        return res;
    }
    const char *source = state.active == FPGA_BITSTREAM_UNKNOWN ? "unknown" :
                         (state.flags & FPGA_PM3_REQUESTED) ? "client (on demand)" :
                         (state.flags & FPGA_PM3_VOLATILE) ? "volatile file" : "embedded";
    PrintAndLogEx(INFO, "FPGA type........ %s", part->type);
    PrintAndLogEx(INFO, "Active target.... %s", pm3_targets[state.active]);
    PrintAndLogEx(INFO, "Image source..... %s", source);
    PrintAndLogEx(INFO, "On-demand loading enabled");
    PrintAndLogEx(INFO, "DONE pin......... %s", (state.flags & FPGA_PM3_DONE) ? "high" : "low");
    if (part->merged && state.available) {
        PrintAndLogEx(INFO, "Embedded image... combined (lf, hf, felica, hf_15)");
    } else {
        for (uint8_t i = FPGA_BITSTREAM_MIN; i <= FPGA_BITSTREAM_MAX; i++) {
            if (state.available & (1u << i)) {
                PrintAndLogEx(INFO, "Embedded image... %s", pm3_targets[i]);
            }
        }
    }
    if (state.pending) {
        PrintAndLogEx(INFO, "Upload........... %s (%u of %u bytes)", pm3_targets[state.pending],
                      state.received, part->payload_size);
    } else {
        PrintAndLogEx(INFO, "Upload........... idle");
    }
    return PM3_SUCCESS;
}

static int CmdHwFpgaOff(const char *Cmd) {
    CLIParserContext *ctx;
    CLIParserInit(&ctx, "hw fpga off", "Turn off the FPGA and antenna field", "hw fpga off");
    void *argtable[] = {arg_param_begin, arg_param_end};
    CLIExecWithReturn(ctx, Cmd, argtable, true);
    CLIParserFree(ctx);

    clearCommandBuffer();
    SendCommandNG(CMD_FPGA_MAJOR_MODE_OFF, NULL, 0);
    return PM3_SUCCESS;
}

static int CmdHwFpgaHelp(const char *Cmd);
static command_t HwFpgaCommands[] = {
    {"help",    CmdHwFpgaHelp,    IfPm3FpgaOnDemand, "This help"},
    {"status",  CmdHwFpgaStatus,  IfPm3FpgaOnDemand, "Show active and embedded FPGA images"},
    {"load",    CmdHwFpgaLoad,    IfPm3FpgaOnDemand, "Load a local .bit file or an internal image"},
    {"off",     CmdHwFpgaOff,     IfPm3FpgaOnDemand, "Turn off the FPGA and antenna field"},
    {NULL, NULL, NULL, NULL}
};

static int CmdHwFpgaHelp(const char *Cmd) {
    (void)Cmd;
    CmdsHelp(HwFpgaCommands);
    return PM3_SUCCESS;
}

int CmdHwFpga(const char *Cmd) {
    return CmdsParse(HwFpgaCommands, *Cmd ? Cmd : "help");
}
#endif // FPGA_ON_DEMAND
