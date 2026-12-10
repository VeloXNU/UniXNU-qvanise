/* Host C unit tests for Nt01UsbSnap framing, bounds/scale validation,
 * base64/RLE encoding, and SXNU1 SNAP control parsing. */
#include "QcomUsbControl.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse_cmd(const char *token, struct sxnu_control_frame *frame)
{
    char line[128];
    int bytes = snprintf(line, sizeof(line), "SXNU1 0000000000000001 00000001 %s", token);
    assert(bytes > 0 && (size_t)bytes < sizeof(line) - 9);
    (void)snprintf(line + bytes, sizeof(line) - (size_t)bytes, " %08x",
                   sxnu_control_crc32(line, (size_t)bytes));
    return sxnu_control_parse(line, strlen(line), frame);
}

int main(void)
{
    struct sxnu_control_frame frame;
    struct sxnu_control_state state;
    sxnu_control_state_reset(&state, 1, 0);

    /* SNAP and SNAP:<scale> parsing */
    assert(parse_cmd("SNAP", &frame));
    assert(frame.verb == SXNU_CONTROL_VERB_SNAP && frame.snap_scale == 1u);
    assert(sxnu_control_accept(&state, &frame) == SXNU_CONTROL_VERB_SNAP);
    assert(sxnu_control_commit(&state, &frame, SXNU_CONTROL_VERB_SNAP));

    assert(parse_cmd("SNAP:2", &frame));
    assert(frame.verb == SXNU_CONTROL_VERB_SNAP && frame.snap_scale == 2u);
    assert(nt01_usb_snap_scale_valid(frame.snap_scale));

    assert(parse_cmd("SNAP:3", &frame));
    assert(frame.verb == SXNU_CONTROL_VERB_SNAP && frame.snap_scale == 3u);
    assert(!nt01_usb_snap_scale_valid(frame.snap_scale));

    assert(parse_cmd("SNAP:0", &frame));
    assert(!nt01_usb_snap_scale_valid(frame.snap_scale));

    /* Malformed SNAP commands must fail parse */
    assert(!parse_cmd("SNAP:", &frame));
    assert(!parse_cmd("SNAP:x", &frame));
    assert(!parse_cmd("SNAP:123", &frame));
    assert(!parse_cmd("SNAP2", &frame));

    /* Base64 encoding check (RFC 4648 vectors) */
    char b64[64];
    assert(nt01_usb_snap_base64_encode((const uint8_t *)"foobar", 6u, b64, sizeof(b64)) == 8u);
    assert(memcmp(b64, "Zm9vYmFy", 8u) == 0);
    assert(nt01_usb_snap_base64_encode((const uint8_t *)"foob", 4u, b64, sizeof(b64)) == 8u);
    assert(memcmp(b64, "Zm9vYg==", 8u) == 0);
    assert(nt01_usb_snap_base64_encode((const uint8_t *)"foobar", 6u, b64, 7u) == 0u);

    /* RLE encoding check */
    uint8_t solid_rgb[30];
    for (size_t i = 0; i < 10u; ++i) {
        solid_rgb[i * 3u] = 0x11;
        solid_rgb[i * 3u + 1u] = 0x22;
        solid_rgb[i * 3u + 2u] = 0x33;
    }
    uint8_t rle_out[32];
    size_t rle_len = nt01_usb_snap_rle_encode(solid_rgb, sizeof(solid_rgb), rle_out, sizeof(rle_out));
    assert(rle_len == 4u);
    assert(rle_out[0] == 10u && rle_out[1] == 0x11 && rle_out[2] == 0x22 && rle_out[3] == 0x33);
    /* Incompressible alternating RGB should return 0 (not larger than raw) */
    uint8_t noisy_rgb[12] = {1,2,3, 4,5,6, 7,8,9, 10,11,12};
    assert(nt01_usb_snap_rle_encode(noisy_rgb, sizeof(noisy_rgb), rle_out, sizeof(rle_out)) == 0u);

    /* Chunk wire formatting + CRC32 verification */
    uint8_t payload[NT01_USB_SNAP_MAX_CHUNK];
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)(i * 37u + 5u);
    char wire[NT01_USB_SNAP_WIRE_CAP];
    size_t wlen = nt01_usb_snap_format_chunk(wire, sizeof(wire), 42u, 3072u, payload, sizeof(payload));
    assert(wlen > 0u && wlen < sizeof(wire));
    assert(wire[0] == '\n' && wire[wlen - 1u] == '\n');
    wire[wlen - 1u] = '\0';
    assert(strncmp(wire + 1u, "SXNU1S 42 3072 ", 15u) == 0);
    /* Verify trailing 8-hex CRC32 matches payload before the space */
    char *last_space = strrchr(wire + 1u, ' ');
    assert(last_space != NULL && strlen(last_space + 1u) == 8u);
    uint32_t expected_crc = nt01_usb_snap_crc32(wire + 1u, (size_t)(last_space - (wire + 1u)));
    uint32_t actual_crc = (uint32_t)strtoul(last_space + 1u, NULL, 16);
    assert(expected_crc == actual_crc);

    /* Bounds check on chunk length and capacity */
    assert(nt01_usb_snap_format_chunk(wire, sizeof(wire), 1u, 0u, payload, NT01_USB_SNAP_MAX_CHUNK + 1u) == 0u);
    assert(nt01_usb_snap_format_chunk(wire, 16u, 1u, 0u, payload, 12u) == 0u);

    /* END frame formatting + CRC32 verification */
    uint32_t data_crc = nt01_usb_snap_crc32(payload, sizeof(payload));
    wlen = nt01_usb_snap_format_end(wire, sizeof(wire), 42u, (uint32_t)sizeof(payload), data_crc);
    assert(wlen > 0u && wire[0] == '\n' && wire[wlen - 1u] == '\n');
    wire[wlen - 1u] = '\0';
    assert(strncmp(wire + 1u, "SXNU1S 42 END 1536 ", 19u) == 0);
    last_space = strrchr(wire + 1u, ' ');
    assert(last_space != NULL && strlen(last_space + 1u) == 8u);
    expected_crc = nt01_usb_snap_crc32(wire + 1u, (size_t)(last_space - (wire + 1u)));
    actual_crc = (uint32_t)strtoul(last_space + 1u, NULL, 16);
    assert(expected_crc == actual_crc);

    puts("PASS test-usb-snap");
    return 0;
}
