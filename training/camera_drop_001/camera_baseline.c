/* Independent Linux V4L2 MPLANE/MMAP baseline; no MPP or frame payload access. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <time.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_BUFFERS 32
struct mapping { void *addr; size_t length; };
static uint64_t now_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
static int call(int fd, unsigned long op, void *arg)
{
    int r;
    do { r = ioctl(fd, op, arg); } while (r < 0 && errno == EINTR);
    return r;
}
static unsigned number(const char *s, unsigned max)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || !*s || *end || n == 0 || n > max) {
        fprintf(stderr, "invalid number: %s (1..%u)\n", s, max); exit(2);
    }
    return (unsigned)n;
}
static void buffer_init(struct v4l2_buffer *b, struct v4l2_plane *p, unsigned planes)
{
    memset(b, 0, sizeof(*b));
    memset(p, 0, VIDEO_MAX_PLANES * sizeof(*p));
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b->memory = V4L2_MEMORY_MMAP;
    b->length = planes;
    b->m.planes = p;
}
int main(int argc, char **argv)
{
    if (argc != 8 || strlen(argv[4]) != 4) {
        fprintf(stderr, "usage: %s DEVICE WIDTH HEIGHT FOURCC SECONDS BUFFERS CSV\n"
                "example: %s /dev/video0 1920 1080 NV12 60 4 /tmp/base.csv\n",
                argv[0], argv[0]); return 2;
    }
    unsigned width = number(argv[2], 32768), height = number(argv[3], 32768);
    unsigned seconds = number(argv[5], 3600), count = number(argv[6], MAX_BUFFERS);
    int fd = -1, streaming = 0, rc = 1;
    unsigned planes = 0;
    uint64_t frames = 0;
    struct mapping maps[MAX_BUFFERS][VIDEO_MAX_PLANES] = {{{0}}};
    struct v4l2_capability cap = {0};
    struct v4l2_format fmt = {0};
    struct v4l2_requestbuffers req = {0};
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    FILE *csv = NULL;
    const char *step = "open";
    fd = open(argv[1], O_RDWR | O_NONBLOCK);
    if (fd < 0) goto out;
    step = "QUERYCAP";
    if (call(fd, VIDIOC_QUERYCAP, &cap) < 0) goto out;
    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    fprintf(stderr, "device=%s driver=%.16s card=%.32s bus=%.32s caps=0x%x\n",
            argv[1], cap.driver, cap.card, cap.bus_info, caps);
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) || !(caps & V4L2_CAP_STREAMING)) {
        errno = ENOTSUP; step = "require MPLANE streaming capture"; goto out;
    }
    fmt.type = type;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = v4l2_fourcc(argv[4][0], argv[4][1], argv[4][2], argv[4][3]);
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    step = "S_FMT";
    if (call(fd, VIDIOC_S_FMT, &fmt) < 0) goto out;
    planes = fmt.fmt.pix_mp.num_planes;
    if (!planes || planes > VIDEO_MAX_PLANES) { errno = EINVAL; goto out; }
    fprintf(stderr, "actual_format=%ux%u fourcc=0x%x planes=%u field=%u colorspace=%u\n",
            fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height, fmt.fmt.pix_mp.pixelformat,
            planes, fmt.fmt.pix_mp.field, fmt.fmt.pix_mp.colorspace);
    for (unsigned p = 0; p < planes; ++p)
        fprintf(stderr, "plane=%u stride=%u sizeimage=%u\n", p,
                fmt.fmt.pix_mp.plane_fmt[p].bytesperline, fmt.fmt.pix_mp.plane_fmt[p].sizeimage);
    /* Fail on substitution: otherwise two runs could silently test different modes. */
    if (fmt.fmt.pix_mp.width != width || fmt.fmt.pix_mp.height != height ||
        fmt.fmt.pix_mp.pixelformat != v4l2_fourcc(argv[4][0], argv[4][1], argv[4][2], argv[4][3])) {
        errno = EINVAL; step = "negotiated format differs from request"; goto out;
    }
    req.type = type; req.memory = V4L2_MEMORY_MMAP; req.count = count;
    step = "REQBUFS";
    if (call(fd, VIDIOC_REQBUFS, &req) < 0) goto out;
    if (!req.count || req.count > MAX_BUFFERS) { errno = EINVAL; goto out; }
    fprintf(stderr, "requested_buffers=%u actual_buffers=%u\n", count, req.count);
    for (unsigned i = 0; i < req.count; ++i) {
        struct v4l2_buffer b;
        struct v4l2_plane p[VIDEO_MAX_PLANES];
        buffer_init(&b, p, planes); b.index = i;
        step = "QUERYBUF";
        if (call(fd, VIDIOC_QUERYBUF, &b) < 0) goto out;
        if (b.length != planes) { errno = EINVAL; goto out; }
        for (unsigned j = 0; j < planes; ++j) {
            step = "mmap";
            void *addr = mmap(NULL, p[j].length, PROT_READ | PROT_WRITE,
                              MAP_SHARED, fd, p[j].m.mem_offset);
            if (addr == MAP_FAILED) goto out;
            maps[i][j].addr = addr; maps[i][j].length = p[j].length;
        }
        step = "initial QBUF";
        if (call(fd, VIDIOC_QBUF, &b) < 0) goto out;
    }
    step = "open CSV (exclusive; existing files are preserved)";
    int outfd = open(argv[7], O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (outfd < 0) goto out;
    csv = fdopen(outfd, "w");
    if (!csv) { int saved = errno; close(outfd); errno = saved; goto out; }
    setvbuf(csv, NULL, _IOFBF, 1024 * 1024);
    if (fprintf(csv, "frame,warmup,index,sequence,flags,driver_us,wait_start_us,dq_start_us,dq_end_us,q_start_us,q_end_us,payload_bytes\n") < 0) goto out;
    step = "STREAMON";
    if (call(fd, VIDIOC_STREAMON, &type) < 0) goto out;
    streaming = 1;
    uint64_t start = now_us(), deadline = start + (uint64_t)seconds * 1000000;
    while (now_us() < deadline) {
        struct v4l2_buffer b;
        struct v4l2_plane p[VIDEO_MAX_PLANES];
        struct pollfd pollfd = {fd, POLLIN, 0};
        uint64_t wait_start = now_us();
        step = "poll (2 second frame timeout)";
        int ready = poll(&pollfd, 1, 2000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { if (!ready) errno = ETIMEDOUT; goto out; }
        if (pollfd.revents & (POLLNVAL | POLLHUP)) { errno = EIO; goto out; }
        if (!(pollfd.revents & POLLIN)) { errno = EIO; goto out; }
        buffer_init(&b, p, planes);
        uint64_t dq_start = now_us();
        step = "DQBUF";
        if (call(fd, VIDIOC_DQBUF, &b) < 0) {
            if (errno == EAGAIN) continue;
            goto out;
        }
        uint64_t dq_end = now_us();
        if (b.index >= req.count || b.length != planes) { errno = EIO; goto out; }
        uint64_t payload = 0;
        for (unsigned j = 0; j < planes; ++j) {
            if (p[j].bytesused > maps[b.index][j].length || p[j].data_offset > p[j].bytesused) {
                errno = EOVERFLOW; step = "plane payload bounds"; goto out;
            }
            payload += p[j].bytesused - p[j].data_offset;
        }
        uint32_t seq = b.sequence, flags = b.flags, index = b.index;
        int64_t driver = (int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec;
        buffer_init(&b, p, planes); b.index = index;
        uint64_t q_start = now_us();
        step = "QBUF";
        if (call(fd, VIDIOC_QBUF, &b) < 0) goto out;
        uint64_t q_end = now_us();
        frames++;
        step = "write CSV";
        if (fprintf(csv, "%" PRIu64 ",%u,%u,%u,%u,%" PRId64 ",%" PRIu64 ",%" PRIu64
                    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                    frames, dq_end - start < 2000000 ? 1U : 0U, index, seq, flags,
                    driver, wait_start, dq_start, dq_end, q_start, q_end, payload) < 0) goto out;
    }
    rc = 0;
out:
    if (rc) fprintf(stderr, "FAIL step=%s errno=%d (%s) frames=%" PRIu64 "\n", step, errno, strerror(errno), frames);
    if (streaming && call(fd, VIDIOC_STREAMOFF, &type) < 0) { perror("STREAMOFF"); rc = 1; }
    for (unsigned i = 0; i < MAX_BUFFERS; ++i)
        for (unsigned j = 0; j < VIDEO_MAX_PLANES; ++j)
            if (maps[i][j].length) munmap(maps[i][j].addr, maps[i][j].length);
    if (fd >= 0) close(fd);
    if (csv && fclose(csv)) { perror("CSV close"); rc = 1; }
    fprintf(stderr, "result=%s frames=%" PRIu64 " (warmup included; inspect CSV flags/gaps separately)\n", rc ? "FAIL" : "completed", frames);
    return rc;
}
