# Volatile FPGA images on Proxmark3

Use a matching client and firmware. The client selects the image family using
the Xilinx part reported in the existing device capabilities.

| Platform    | Board      | Xilinx part   | Payload (bytes) |
|-------------|------------|---------------|----------------:|
| PM3GENERIC  | RDV2, Easy | `2s30vq100`   |          42,096 |
| PM3RDV4     | RDV4       | `2s30vq100`   |          42,096 |
| PM3ULTIMATE | Ultimate   | `2s50tq144`   |          69,900 |
| PM3ICOPYX   | iCopy-X    | `3s100evq100` |          72,668 |

With `FPGA_ON_DEMAND=1`, the client embeds nine images from `fpga/`.
RDV2, Easy, RDV4 and Ultimate use a separate image for each role.

| Role     | RDV2, Easy, RDV4      | Ultimate                  |
|----------|-----------------------|---------------------------|
| `lf`     | `fpga_pm3_lf.bit`     | `fpga_pm3_ult_lf.bit`     |
| `hf`     | `fpga_pm3_hf.bit`     | `fpga_pm3_ult_hf.bit`     |
| `hf_15`  | `fpga_pm3_hf_15.bit`  | `fpga_pm3_ult_hf_15.bit`  |
| `felica` | `fpga_pm3_felica.bit` | `fpga_pm3_ult_felica.bit` |

iCopy-X uses `fpga_icopyx_hf.bit` for all four roles. The ARM switches
between LF and HF via GPIO. Keeping any role in flash stores the combined
image once.

See [Adding an image](#add-an-fpga-image-for-an-arm-command) for a worked
example of using a new design from ARM code.

## Build and load images

Build both the client and the firmware with `FPGA_ON_DEMAND=1` (CMake
`-DFPGA_ON_DEMAND=ON`) to enable automatic transfers and the `hw fpga`
menu. For Make, run `make FPGA_ON_DEMAND=1 client fullimage` from the
repository root or set the option in `Makefile.platform`. With CMake, set
the option in each build directory, including the client build.

The default client omits the Xilinx images, transfer handler and menu.
The default firmware loads only embedded images. An enabled client can also
be used with default firmware. The original `hw fpgaoff` command remains
available in either configuration. The client reads the
on-demand flag from the capabilities reply. Listing commands requires no
extra device request.

These examples assume a generic board or RDV4 with LF kept in flash
(e.g. `FPGA_FORCE_IN_FLASH=lf`).

```text
hw fpga status
hw fpga load --file fpga_pm3_lf.bit
hw fpga status
hw fpga load --internal lf
hw fpga off
```

- `status` lists the embedded targets, active target, source, DONE pin and
  progress of an incomplete upload.
- `load` accepts exactly one source. A valid new load replaces any interrupted
  transfer from byte zero. An internal load always restores the embedded copy,
  even for the current target.
- `off` turns off the field and invalidates the cache. It holds an external or
  unfinished image in reset. `hw fpgaoff` remains available.
- A file upload only configures volatile FPGA memory. It never writes ARM flash.

The client checks the Xilinx container, part, sync bytes and exact payload
size (section `e`) before uploading. The design name in the header selects
the role. Known designs use the names above with the `.ncd` extension.
Other designs appear as `custom` and receive no standard PM3 setup command.

Use trusted images built for the actual board. DONE confirms configuration
only. RDV2 and RDV4 files can share the same part and design name despite
different analog circuitry. The filename on disk does not select a role.
Prefer `--internal` for the board-specific version shipped with the firmware.

## On-demand loading

The normal firmware build still embeds all enabled images. To let the ARM ask
the client for missing images, use a matching client and build the firmware with
these settings in `Makefile.platform` (RDV2 example).

```make
PLATFORM=PM3GENERIC
FPGA_ON_DEMAND=1
```

For CMake use `-DFPGA_ON_DEMAND=ON`. The default standalone mode
(`LF_SAMYRUN`) keeps LF in flash. Set `STANDALONE=` to omit the standalone
mode and all images. To keep extra images, use `FPGA_FORCE_IN_FLASH=lf hf`
in `Makefile.platform` or `-DFPGA_FORCE_IN_FLASH="lf hf"` with CMake.
Valid roles are `lf`, `hf`, `hf_15` and `felica`.

Declare every image required by a standalone in its own C file, including
images selected by functions it calls. For example, a mode using both
HF and ISO 15693 declares

```c
#define FPGA_EMBED_IN_FLASH_HF
#define FPGA_EMBED_IN_FLASH_HF_15
```

The ARM preprocessor collects these definitions, including conditional ones.
`DANKARMULTI` inherits them from the modes it includes. Each image is packed
once, even when several modes or the user request it. A disabled or unknown
image causes a build error.

Run normal commands such as `hf search` directly. The ARM reuses a matching
active image while DONE is high, then prefers an embedded copy on a cache miss.
Only a running host command can request a missing image. Connecting the client
does not upload anything. The device requests a role, never a local path.
A manual `--internal` request still requires a copy in flash.

Use `hw fpga status` to check the source of the active image.

| Image source         | Where the image came from                    |
|----------------------|----------------------------------------------|
| `client (on demand)` | The ARM requested the image from the client. |
| `volatile file`      | The user loaded a `.bit` file with `--file`. |
| `embedded`           | The ARM loaded the image from its flash.     |

Drivers call the native [`FpgaDownloadAndGo()`](../common_arm/fpga/fpga_loader.c)
for each image they need. The loader selects the source at that point, even
when a command changes roles midway through an operation. For example,
`hw tune` can load LF from flash and request HF from the client.

The loader returns `false` on failure. The driver runs its normal cleanup
and reports the error through the command's existing response, usually
`PM3_EIO`. A command that skips its radio reply, such as `hf 14a raw -r`,
can return before the error arrives.

The client gives requested blocks priority until it sends the last one.
One ordinary NG command may already be in flight. The ARM queues it on the
same transport and dispatches it once after the current handler returns.
It rejects overflow and commands from the other transport with
`PM3_EOPABORTED`. A break or upload abort cancels the transfer. Failed
transfers discard queued work and never replay a radio command.
A malformed NG frame can still abort a transfer on either link because
the receiver validates the frame before reporting its source. The connection
handshake can retry an aborted startup ping once.

When closing, the client continues to serve requests until the ARM
acknowledges `CMD_QUIT_SESSION` or the wait times out. This also covers a
script ending with a no-reply command. Use a matching client and firmware.

Raw LF streams select LF via `CMD_SET_FPGAMODE` before leaving framed
mode. No block requests can be sent during the raw transfer. LF simulation
selects LF at the start of the upload. If the image is lost, the ARM
rejects the remaining chunks and playback. Restart the upload from the
first chunk. Boot and standalone modes can only use local images.

Version 2 of the PM3 loader uses a 32-bit byte offset and a 32-bit progress
counter. Each NG request identifies the version, role, transfer number and
offset. The client echoes the eight-byte header and sends up to 616 data bytes.
The ARM checks each reply before clocking it into the FPGA. A rejected request,
an unexpected block or a missing reply (750 ms per block) cancels the command
and clears the incomplete configuration. Retry the command after reconnecting.
Once a configuration is complete it can run without further transfers until
the next image change, as long as the board stays powered.

## Interrupted manual uploads

Starting a file upload clears the previous configuration. Only the transport
that started it can write blocks or finish it. A new load or an explicit
reset can discard the partial upload from either connection. The ARM checks
the offset and INIT pin for each block. It records the image as active only
after `FINISH` confirms the full length and DONE. The FPGA checks the
configuration CRC in the bitstream. The transport also uses the standard
[NG frame CRC](new_frame_format.md) by default on the FPC UART (BlueShark).

Reconnecting the client does not reload the FPGA or resume an interrupted
command. If the board stayed powered, use `hw fpga status` after reconnecting.

- If an upload is pending, repeat `hw fpga load` to restart at byte zero, or
  use `hw fpga off` to discard it. DONE may be high after the last block.
- If the final reply was lost, the image may already be active. Check the
  target and source before reloading. These fields cannot distinguish two
  files for the same target.

## Add an FPGA image for an ARM command

An ARM function selects an image by **role**. The client maps the role and
the FPGA part to a file. For a command that uses an existing image, skip to
[select the image on the ARM](#select-the-image-on-the-arm) and use its
existing role, for example `FPGA_BITSTREAM_LF`.

The following example adds a hypothetical `demo` role for the XC2S30 shared
by RDV2, Easy and RDV4. The example assumes one design works on all three.
Keep the command and its handler limited to supported boards. In particular,
iCopy-X maps every role to its combined image.

### Register the design

1. Put the complete Xilinx file in `fpga/fpga_pm3_demo.bit`. Its header must
   contain `fpga_pm3_demo.ncd` in section `a` and `2s30vq100` in section `b`.
   Section `e` must hold the 42,096-byte payload. Renaming a file on disk
   leaves the header unchanged. A registered design must handle the standard
   SPI command that sets `FPGA_MAJOR_MODE_OFF` after configuration.
2. In `common_fpga/fpga.h`, insert the new role after `FPGA_BITSTREAM_HF_15`
   and update the upper bound. Keep the existing wire IDs unchanged.

   ```c
   FPGA_BITSTREAM_DEMO = 5,
   FPGA_BITSTREAM_MAX = FPGA_BITSTREAM_DEMO,
   FPGA_BITSTREAM_CUSTOM = 6,
   ```

   ID 5 is the last free slot before `CUSTOM`. The loader iterates over
   contiguous IDs and uses one bit per ID in the 8-bit `available` mask.
3. In `client/src/cmdfpga.c`, add `[FPGA_BITSTREAM_DEMO] = "demo",` to
   `pm3_targets`. Add the following entry to the XC2S30 image table in
   `pm3_part()`.

   ```c
   [FPGA_BITSTREAM_DEMO] = IMAGE(fpga_pm3_demo),
   ```

4. In `tools/fpga_compress/fpga_compress.c`, extend
   `generate_fpga_version_info()` to map `fpga_pm3_demo.ncd` to
   `FPGA_BITSTREAM_DEMO` before the `UNKNOWN` fallback. This lets the ARM
   find the same role in flash.

### Include the image in both build systems

Add the client file **outside** the loop shared with Ultimate. In the ARM
build, add the role before `FPGA_BITSTREAMS` is constructed, inside the
non-PM5 block. The prefix check limits this example to XC2S30 builds.

```make
# client/Makefile, alongside the iCopy-X entry
PM3_CLIENT_BITS += ../fpga/fpga_pm3_demo.bit

# common_arm/Makefile.hal
ifeq ($(FPGA_PREFIX),fpga_pm3)
    FPGA_ROLES += demo
endif
```

```cmake
# client/FPGA.cmake, before add_custom_command()
list(APPEND PM3_BITS "${PM3_ROOT}/fpga/fpga_pm3_demo.bit")

# common_arm/Hal.cmake
if (FPGA_PREFIX STREQUAL "fpga_pm3")
    list(APPEND FPGA_ROLES demo)
endif ()
```

The builds generate `fpga_pm3_data.h` and `fpga_version_info.c` from the
existing `.bit` files. To build the design from HDL in this repository,
follow the XC2S30 target in `fpga/proxmark3_fpga.mk`, add the new target
to `TARGETS` and the checks in `.github/workflows/fpga-pm3.yml`, then run
`make -C fpga fpga_pm3_demo`.

### Select the image on the ARM

Check the return value in the driver before using the FPGA. The same call
works for both firmware configurations. There is no command-to-image table.

```c
static int demo_start(const demo_t *params) {
    if (!FpgaDownloadAndGo(FPGA_BITSTREAM_DEMO)) {
        return PM3_EIO;
    }
    return demo_run(params);
}
```

Validate the command payload before calling the driver and send its result
once. If a later load fails, release buffers and restore settings through
the driver's normal cleanup path. Antenna tuning in
[`armsrc/appmain.c`](../armsrc/appmain.c) shows this for two roles.

Loading from flash reclaims `BigBuf` for decompression. Load before
allocating scratch space and use `FpgaDownloadAndGo_keep_EM()` to preserve
emulator memory. A client transfer uses a shared command buffer outside
`BigBuf`. A standalone using this role must declare
`#define FPGA_EMBED_IN_FLASH_DEMO`.

For an HF design, check the role tests in `common_arm/fpga/fpga_core.c`
for SSC framing, DMA and field timeout handling.

### Check the result

Build the matching client and firmware from the repository root.

```sh
make PLATFORM=PM3GENERIC FPGA_ON_DEMAND=1 STANDALONE= client fullimage
```

With that firmware installed, run `hw fpga off`, invoke the new command,
then check `hw fpga status`. Expect target `demo`, source `client (on demand)`,
DONE high and an idle upload. To test the flash path, rebuild the firmware
with `FPGA_FORCE_IN_FLASH=demo`. After installing it, run
`hw fpga load --internal demo` and check for `embedded` in `hw fpga status`.
