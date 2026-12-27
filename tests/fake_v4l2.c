/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A capture card for tests, loaded with LD_PRELOAD: it answers the V4L2 calls on /dev/video7 and hides real cards.
 *
 *   FAKE_V4L2          FORMAT:WIDTHxHEIGHT:FILE, with the format as a fourcc (NV12, YUYV, MJPG) and the file holding
 *                      the frames back to back
 *   FAKE_V4L2_FAULTS   any of "bad=N" (every Nth buffer is marked as damaged), "short=N" (or cut short), "silent=N"
 *                      (no signal after N frames, for a second), "unplug=N" (gone after N frames, for a second) and
 *                      "busy=N" (another program uses it the first N times it is started)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { BUFFERS = 4, MAX_FRAMES = 1000 };
static const double kFps = 60;

static int device = -1;
static char fourcc[5];
static unsigned width, height;
static unsigned char* data;
static size_t frame_at[MAX_FRAMES + 1];
static unsigned frame_count;
static unsigned bad_every, short_every, silent_after, unplug_after, busy;
static double gone_until, silent_until;

static struct {
    void* memory;
    int queued;
} buffers[BUFFERS];
static int order[BUFFERS], waiting;   /* queued buffers, oldest first */
static size_t buffer_bytes;
static double started;
static unsigned sequence;             /* the next frame's */
static unsigned total;                /* frames since the program began */

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static unsigned fault(const char* name) {
    const char* faults = getenv("FAKE_V4L2_FAULTS");
    const char* found = faults ? strstr(faults, name) : NULL;
    return found ? (unsigned)atoi(found + strlen(name) + 1) : 0;
}

static void setup(void) {
    static int done;
    char file[512];
    if (done) return;
    done = 1;
    const char* spec = getenv("FAKE_V4L2");
    if (!spec || sscanf(spec, "%4[^:]:%ux%u:%511s", fourcc, &width, &height, file) != 4) return;
    FILE* in = fopen(file, "rb");
    if (!in) return;
    fseek(in, 0, SEEK_END);
    const size_t bytes = (size_t)ftell(in);
    rewind(in);
    data = malloc(bytes);
    if (fread(data, 1, bytes, in) != bytes) return;
    fclose(in);
    if (!strcmp(fourcc, "MJPG")) {   /* a new picture begins at every FF D8 FF */
        for (size_t i = 0; i + 2 < bytes && frame_count < MAX_FRAMES; ++i) {
            if (data[i] == 0xFF && data[i + 1] == 0xD8 && data[i + 2] == 0xFF) frame_at[frame_count++] = i;
        }
    } else {
        const size_t frame = (size_t)width * height * (strcmp(fourcc, "NV12") ? 4 : 3) / 2;
        for (size_t i = 0; i + frame <= bytes && frame_count < MAX_FRAMES; i += frame) frame_at[frame_count++] = i;
    }
    frame_at[frame_count] = bytes;
    buffer_bytes = (size_t)width * height * 2;
    bad_every = fault("bad");
    short_every = fault("short");
    silent_after = fault("silent");
    unplug_after = fault("unplug");
    busy = fault("busy");
}

static int fail(int error) {
    errno = error;
    return -1;
}

static int dequeue(struct v4l2_buffer* out) {
    if (now() < gone_until) return fail(ENODEV);
    if (unplug_after && total >= unplug_after) {
        unplug_after = 0;
        gone_until = now() + 1;
        return fail(ENODEV);
    }
    if (silent_after && total >= silent_after) {
        silent_after = 0;
        silent_until = now() + 1;
    }
    const double time = started + sequence / kFps;
    if (now() < silent_until || now() < time) return fail(EAGAIN);
    /* Frames without a free buffer are lost, but counted. */
    if (!waiting) {
        ++sequence;
        return fail(EAGAIN);
    }
    const int index = order[0];
    memmove(order, order + 1, sizeof order - sizeof order[0]);
    --waiting;
    buffers[index].queued = 0;
    const unsigned frame = total % frame_count;
    size_t bytes = frame_at[frame + 1] - frame_at[frame];
    memcpy(buffers[index].memory, data + frame_at[frame], bytes);
    ++total;
    out->index = (unsigned)index;
    out->flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    if (bad_every && total % bad_every == 0) out->flags |= V4L2_BUF_FLAG_ERROR;
    if (short_every && total % short_every == 0) bytes /= 2;
    out->bytesused = (unsigned)bytes;
    out->sequence = sequence++;
    out->timestamp.tv_sec = (time_t)time;
    out->timestamp.tv_usec = (suseconds_t)((time - (double)(time_t)time) * 1e6);
    return 0;
}

int open(const char* path, int flags, ...) {
    static int (*real)(const char*, int, ...);
    if (!real) real = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open");
    va_list args;
    va_start(args, flags);
    const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(args, int) : 0;
    va_end(args);
    if (strncmp(path, "/dev/video", 10)) return real(path, flags, mode);
    setup();
    if (strcmp(path, "/dev/video7") || !frame_count || now() < gone_until) return fail(ENOENT);
    return device = eventfd(1, 0);
}

int ioctl(int fd, unsigned long request, ...) {
    static int (*real)(int, unsigned long, ...);
    if (!real) real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    va_list args;
    va_start(args, request);
    void* argument = va_arg(args, void*);
    va_end(args);
    if (fd != device || device < 0) return real(fd, request, argument);
    if (now() < gone_until) return fail(ENODEV);
    switch (request) {
    case VIDIOC_QUERYCAP: {
        struct v4l2_capability* c = argument;
        strcpy((char*)c->card, "Fake card: Fake card");
        c->capabilities = V4L2_CAP_DEVICE_CAPS;
        c->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
        return 0;
    }
    case VIDIOC_ENUM_FMT: {
        struct v4l2_fmtdesc* f = argument;
        if (f->index) return fail(EINVAL);
        f->pixelformat = v4l2_fourcc(fourcc[0], fourcc[1], fourcc[2], fourcc[3]);
        return 0;
    }
    case VIDIOC_ENUM_FRAMESIZES: {
        struct v4l2_frmsizeenum* f = argument;
        if (f->index) return fail(EINVAL);
        f->type = V4L2_FRMSIZE_TYPE_DISCRETE;
        f->discrete.width = width;
        f->discrete.height = height;
        return 0;
    }
    case VIDIOC_ENUM_FRAMEINTERVALS: {
        struct v4l2_frmivalenum* f = argument;
        if (f->index > 1) return fail(EINVAL);
        f->type = V4L2_FRMIVAL_TYPE_DISCRETE;
        f->discrete.numerator = 1;
        f->discrete.denominator = f->index ? (unsigned)kFps : 30;
        return 0;
    }
    case VIDIOC_S_FMT: {
        struct v4l2_format* f = argument;
        f->fmt.pix.width = width;
        f->fmt.pix.height = height;
        f->fmt.pix.pixelformat = v4l2_fourcc(fourcc[0], fourcc[1], fourcc[2], fourcc[3]);
        f->fmt.pix.bytesperline = !strcmp(fourcc, "YUYV") ? 2 * width : !strcmp(fourcc, "NV12") ? width : 0;
        f->fmt.pix.sizeimage = (unsigned)buffer_bytes;
        return 0;
    }
    case VIDIOC_S_PARM: return 0;
    case VIDIOC_REQBUFS: {
        struct v4l2_requestbuffers* r = argument;
        r->count = BUFFERS;
        waiting = 0;
        for (int i = 0; i < BUFFERS; ++i) {
            if (!buffers[i].memory) buffers[i].memory = malloc(buffer_bytes);
            buffers[i].queued = 0;
        }
        return 0;
    }
    case VIDIOC_QUERYBUF: {
        struct v4l2_buffer* b = argument;
        b->length = (unsigned)buffer_bytes;
        b->m.offset = b->index * 4096;
        return 0;
    }
    case VIDIOC_QBUF: {
        struct v4l2_buffer* b = argument;
        if (b->index >= BUFFERS || buffers[b->index].queued) return fail(EINVAL);
        buffers[b->index].queued = 1;
        order[waiting++] = (int)b->index;
        return 0;
    }
    case VIDIOC_DQBUF: return dequeue(argument);
    case VIDIOC_STREAMON:
        if (busy) {
            --busy;
            return fail(EBUSY);
        }
        started = now() + 0.1;
        sequence = 0;
        return 0;
    case VIDIOC_STREAMOFF: waiting = 0; return 0;
    default: return fail(ENOTTY);   /* like uvcvideo: no DV timings and no events */
    }
}

int poll(struct pollfd* fds, nfds_t count, int timeout) {
    static int (*real)(struct pollfd*, nfds_t, int);
    if (!real) real = (int (*)(struct pollfd*, nfds_t, int))dlsym(RTLD_NEXT, "poll");
    if (count != 1 || fds->fd != device || device < 0) return real(fds, count, timeout);
    const double until = now() + timeout / 1e3;
    for (;;) {
        const double t = now();
        if (t < gone_until) {
            fds->revents = POLLERR | POLLHUP;
            return 1;
        }
        if (t >= silent_until && t >= started + sequence / kFps) {
            fds->revents = POLLIN;
            return 1;
        }
        if (t >= until) {
            fds->revents = 0;
            return 0;
        }
        usleep(500);
    }
}

void* mmap(void* address, size_t length, int protection, int flags, int fd, off_t offset) {
    static void* (*real)(void*, size_t, int, int, int, off_t);
    if (fd >= 0 && fd == device) return buffers[offset / 4096].memory;
    if (!real) real = (void* (*)(void*, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
    return real(address, length, protection, flags, fd, offset);
}

int munmap(void* address, size_t length) {
    static int (*real)(void*, size_t);
    for (int i = 0; i < BUFFERS; ++i) {
        if (address && address == buffers[i].memory) return 0;
    }
    if (!real) real = (int (*)(void*, size_t))dlsym(RTLD_NEXT, "munmap");
    return real(address, length);
}

int close(int fd) {
    static int (*real)(int);
    if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, "close");
    if (fd == device) device = -1;
    return real(fd);
}
