/*
 * TT Audio ALSA plugin - Wine's ALSA sound driver plays through this "sound card".
 * It hands the sound to the TT Play app (TT Audio server), which plays it with Android
 * AAudio. See ttaudio-protocol.h. Original code written for TT Play.
 *
 * ALSA configuration (written by the app):
 *   pcm_type.ttplay { lib "/path/libasound_module_pcm_ttplay.so" }
 *   pcm.!default { type ttplay socket "/path/ttaudio" hint { description "TT Play sound" } }
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ttaudio-protocol.h"

typedef struct {
    snd_pcm_ioplug_t io;
    char *socket_path;
    int fd;
    struct tta_shared *sh;
    uint8_t *data;
    size_t map_size;
    uint32_t buffer_frames;
    uint32_t frame_bytes;
} tta_t;

static int connect_server(const char *path)
{
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    return fd;
}

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        if (n == 0) return -EPIPE;
        p += n; len -= (size_t)n;
    }
    return 0;
}

/* Sends a command and waits for the server's one-byte answer. */
static int command(tta_t *t, uint32_t cmd)
{
    unsigned char ack = 0;
    int err;
    if (t->fd < 0) return -EBADFD;
    if ((err = write_all(t->fd, &cmd, sizeof(cmd))) < 0) return err;
    if ((err = read_all(t->fd, &ack, 1)) < 0) return err;
    return ack == 1 ? 0 : -EIO;
}

static void unmap_ring(tta_t *t)
{
    if (t->sh) munmap(t->sh, t->map_size);
    t->sh = NULL;
    t->data = NULL;
    t->map_size = 0;
}

static void program_name(char *out, size_t size)
{
    char buf[1024];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0) close(fd);
    snprintf(out, size, "?");
    if (n <= 0) return;
    buf[n] = 0;
    /* Wine: argv[0] is the loader, argv[1] the Windows program */
    const char *arg = buf;
    size_t first = strlen(buf);
    if ((ssize_t)first + 1 < n && buf[first + 1]) arg = buf + first + 1;
    const char *base = arg;
    for (const char *p = arg; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    snprintf(out, size, "%s", base);
}

static int tta_hw_params(snd_pcm_ioplug_t *io, snd_pcm_hw_params_t *params)
{
    tta_t *t = io->private_data;
    struct tta_hello hello;
    struct tta_reply reply;
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))];
    int err, ringfd = -1;
    (void)params;

    /* A second hw_params (new format) starts a fresh connection. */
    if (t->sh) {
        unmap_ring(t);
        close(t->fd);
        t->fd = connect_server(t->socket_path);
        if (t->fd < 0) { err = t->fd; t->fd = -1; return err; }
        io->poll_fd = t->fd;
    }

    memset(&hello, 0, sizeof(hello));
    hello.magic = TTA_MAGIC;
    hello.version = TTA_VERSION;
    hello.rate = io->rate;
    hello.channels = io->channels;
    hello.format = io->format == SND_PCM_FORMAT_FLOAT_LE ? TTA_FMT_F32 : TTA_FMT_S16;
    hello.buffer_frames = (uint32_t)io->buffer_size;
    program_name(hello.app, sizeof(hello.app));
    if ((err = write_all(t->fd, &hello, sizeof(hello))) < 0) return err;

    memset(&msg, 0, sizeof(msg));
    iov.iov_base = &reply;
    iov.iov_len = sizeof(reply);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t n;
    do n = recvmsg(t->fd, &msg, MSG_CMSG_CLOEXEC); while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(reply)) return n < 0 ? -errno : -EPROTO;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            memcpy(&ringfd, CMSG_DATA(c), sizeof(int));
    }
    if (reply.magic != TTA_MAGIC || reply.status != 0) {
        if (ringfd >= 0) close(ringfd);
        return reply.status ? reply.status : -EPROTO;
    }
    if (ringfd < 0) return -EPROTO;

    t->buffer_frames = reply.buffer_frames;
    t->frame_bytes = (uint32_t)(snd_pcm_format_physical_width(io->format) / 8 * io->channels);
    t->map_size = TTA_DATA_OFFSET + (size_t)t->buffer_frames * t->frame_bytes;
    void *p = mmap(NULL, t->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, ringfd, 0);
    close(ringfd);
    if (p == MAP_FAILED) { t->sh = NULL; return -errno; }
    t->sh = p;
    t->data = (uint8_t *)p + TTA_DATA_OFFSET;
    return 0;
}

static int tta_prepare(snd_pcm_ioplug_t *io)
{
    tta_t *t = io->private_data;
    return t->sh ? command(t, TTA_CMD_STOP) : 0;
}

static int tta_start(snd_pcm_ioplug_t *io)
{
    tta_t *t = io->private_data;
    return command(t, TTA_CMD_START);
}

static int tta_stop(snd_pcm_ioplug_t *io)
{
    tta_t *t = io->private_data;
    return t->sh ? command(t, TTA_CMD_STOP) : 0;
}

static int tta_pause(snd_pcm_ioplug_t *io, int enable)
{
    tta_t *t = io->private_data;
    return command(t, enable ? TTA_CMD_PAUSE : TTA_CMD_RESUME);
}

static snd_pcm_sframes_t tta_pointer(snd_pcm_ioplug_t *io)
{
    tta_t *t = io->private_data;
    if (!t->sh || !t->buffer_frames) return 0;
    uint64_t rd = __atomic_load_n(&t->sh->read_pos, __ATOMIC_ACQUIRE);
    return (snd_pcm_sframes_t)(rd % t->buffer_frames);
}

static snd_pcm_sframes_t tta_transfer(snd_pcm_ioplug_t *io, const snd_pcm_channel_area_t *areas,
                                      snd_pcm_uframes_t offset, snd_pcm_uframes_t size)
{
    tta_t *t = io->private_data;
    if (!t->sh) return -EBADFD;
    const uint8_t *src = (const uint8_t *)areas[0].addr + (areas[0].first + areas[0].step * offset) / 8;
    uint64_t wr = __atomic_load_n(&t->sh->write_pos, __ATOMIC_RELAXED);
    uint64_t rd = __atomic_load_n(&t->sh->read_pos, __ATOMIC_ACQUIRE);
    uint64_t space = t->buffer_frames - (wr - rd);
    if (size > space) size = space;
    snd_pcm_uframes_t done = 0;
    while (done < size) {
        uint32_t pos = (uint32_t)((wr + done) % t->buffer_frames);
        snd_pcm_uframes_t chunk = size - done;
        if (chunk > t->buffer_frames - pos) chunk = t->buffer_frames - pos;
        memcpy(t->data + (size_t)pos * t->frame_bytes, src + (size_t)done * t->frame_bytes,
               (size_t)chunk * t->frame_bytes);
        done += chunk;
    }
    __atomic_store_n(&t->sh->write_pos, wr + done, __ATOMIC_RELEASE);
    return (snd_pcm_sframes_t)done;
}

static int tta_close(snd_pcm_ioplug_t *io)
{
    tta_t *t = io->private_data;
    unmap_ring(t);
    if (t->fd >= 0) close(t->fd);
    free(t->socket_path);
    free(t);
    return 0;
}

static const snd_pcm_ioplug_callback_t tta_callbacks = {
    .start = tta_start,
    .stop = tta_stop,
    .pointer = tta_pointer,
    .transfer = tta_transfer,
    .close = tta_close,
    .hw_params = tta_hw_params,
    .prepare = tta_prepare,
    .pause = tta_pause,
};

static int set_constraints(snd_pcm_ioplug_t *io)
{
    static const unsigned int access_list[] = { SND_PCM_ACCESS_RW_INTERLEAVED, SND_PCM_ACCESS_MMAP_INTERLEAVED };
    static const unsigned int formats[] = { SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_FLOAT_LE };
    int err;
    if ((err = snd_pcm_ioplug_set_param_list(io, SND_PCM_IOPLUG_HW_ACCESS, 2, access_list)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_list(io, SND_PCM_IOPLUG_HW_FORMAT, 2, formats)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_minmax(io, SND_PCM_IOPLUG_HW_CHANNELS, 1, 2)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_minmax(io, SND_PCM_IOPLUG_HW_RATE, 8000, 192000)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_minmax(io, SND_PCM_IOPLUG_HW_PERIOD_BYTES, 128, 256 * 1024)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_minmax(io, SND_PCM_IOPLUG_HW_PERIODS, 2, 64)) < 0) return err;
    if ((err = snd_pcm_ioplug_set_param_minmax(io, SND_PCM_IOPLUG_HW_BUFFER_BYTES, 1024, 2 * 1024 * 1024)) < 0) return err;
    return 0;
}

SND_PCM_PLUGIN_DEFINE_FUNC(ttplay)
{
    snd_config_iterator_t i, next;
    const char *socket_path = NULL;
    tta_t *t;
    int err;
    (void)root;

    snd_config_for_each(i, next, conf) {
        snd_config_t *n = snd_config_iterator_entry(i);
        const char *id;
        if (snd_config_get_id(n, &id) < 0) continue;
        if (!strcmp(id, "comment") || !strcmp(id, "type") || !strcmp(id, "hint")) continue;
        if (!strcmp(id, "socket")) {
            if (snd_config_get_string(n, &socket_path) < 0) { SNDERR("socket must be a string"); return -EINVAL; }
            continue;
        }
        SNDERR("Unknown field %s", id);
        return -EINVAL;
    }
    if (!socket_path) { SNDERR("TT Play sound: no socket given"); return -EINVAL; }
    if (stream != SND_PCM_STREAM_PLAYBACK) return -ENOTSUP;   /* playback only for now */

    t = calloc(1, sizeof(*t));
    if (!t) return -ENOMEM;
    t->socket_path = strdup(socket_path);
    t->fd = connect_server(socket_path);
    if (t->fd < 0) {
        err = t->fd;
        free(t->socket_path);
        free(t);
        return err;   /* the app's sound server is not running: no sound card */
    }

    t->io.version = SND_PCM_IOPLUG_VERSION;
    t->io.name = "TT Play sound";
    t->io.callback = &tta_callbacks;
    t->io.private_data = t;
    t->io.poll_fd = t->fd;
    t->io.poll_events = POLLOUT;
    t->io.mmap_rw = 0;

    if ((err = snd_pcm_ioplug_create(&t->io, name, stream, mode)) < 0) {
        close(t->fd);
        free(t->socket_path);
        free(t);
        return err;
    }
    if ((err = set_constraints(&t->io)) < 0) {
        snd_pcm_ioplug_delete(&t->io);
        return err;
    }
    *pcmp = t->io.pcm;
    return 0;
}

SND_PCM_PLUGIN_SYMBOL(ttplay);
