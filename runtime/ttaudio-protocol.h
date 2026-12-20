/*
 * TT Audio protocol - how Windows programs' sound gets from Wine to the TT Play app.
 *
 *   Windows program -> Wine (winealsa) -> libasound -> TT Audio ALSA plugin
 *       -> Unix socket + shared ring buffer -> TT Audio server in the app -> Android AAudio
 *
 * One socket connection carries one sound stream. The plugin sends TTA_HELLO with the
 * format; the server answers with a shared-memory ring buffer (file descriptor passed with
 * SCM_RIGHTS). Sound data only goes through the ring: the plugin moves write_pos forward,
 * the server moves read_pos forward as Android plays it. Commands (start, stop, ...) go
 * over the socket and are answered with one byte, so both sides agree on the positions.
 *
 * The same file is used by tt-play-engine (plugin) and by the TT Play app (server);
 * keep both copies identical. Original code written for TT Play.
 */
#ifndef TTAUDIO_PROTOCOL_H
#define TTAUDIO_PROTOCOL_H

#include <stdint.h>

#define TTA_MAGIC   0x31415454u   /* "TTA1" */
#define TTA_VERSION 1

enum tta_format {
    TTA_FMT_S16 = 1,    /* signed 16-bit little endian */
    TTA_FMT_F32 = 2,    /* 32-bit float little endian */
};

enum tta_cmd {
    TTA_CMD_START = 1,    /* start playing what is in the ring */
    TTA_CMD_STOP = 2,     /* stop and forget unplayed sound; positions back to 0 */
    TTA_CMD_PAUSE = 3,
    TTA_CMD_RESUME = 4,
};

struct tta_hello {
    uint32_t magic;
    uint32_t version;
    uint32_t rate;           /* frames per second */
    uint32_t channels;
    uint32_t format;         /* enum tta_format */
    uint32_t buffer_frames;  /* size of the ring, in frames */
    char     app[64];        /* program name, for the app's log */
};

struct tta_reply {
    uint32_t magic;
    int32_t  status;         /* 0 = ok, otherwise a negative errno */
    uint32_t buffer_frames;
    uint32_t reserved;
};

/* Placed at the start of the shared memory; sound data follows at offset TTA_DATA_OFFSET. */
struct tta_shared {
    volatile uint64_t write_pos;     /* frames written by the plugin (only grows, reset by STOP) */
    volatile uint64_t read_pos;      /* frames played by the server (only grows, reset by STOP) */
    volatile uint32_t running;       /* 1 while the server should consume */
    uint32_t buffer_frames;
    uint32_t frame_bytes;
    uint32_t underruns;              /* times the server ran out of sound */
};

#define TTA_DATA_OFFSET 64
#define TTA_SOCKET_NAME "ttaudio"

#endif
