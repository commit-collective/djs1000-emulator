/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * djsdev: LD_PRELOAD shim that stands in for the sampler's board devices
 * so the stock application runs under qemu-arm user mode.
 *
 * Every open() of a device in FAKE_DEVS gets either a descriptor on /dev/zero
 * ("zero": reads return zeros at once) or one end of a Unix socket pair
 * ("sock": pollable, so the app's epoll on it works). Each call is logged to
 * stderr with a "[djsdev]" prefix.
 *
 * The SPI links to the panel MCU (subucom_spi) and the codec (cdc_spi) follow
 * Pioneer's own driver, arch/arm/mach-mx6/subucom_spi.c in the GPL sources:
 * the app sets the frame to send with SUBUCOM_IOC_MESSAGE, starts a timer with
 * WR_TIMER_STATUS, and the driver exchanges a frame every TIMER_INTERVAL ms.
 * After each exchange the reply is kept, the device polls readable, and read()
 * returns the latest reply (rx_bytes long). Here a thread per device does the
 * ticking, and spi_reply() makes up the reply. cdc_spi2.0 is the same driver
 * with 4-byte replies: the touch strip. New transmit frames are logged,
 * which shows the command sequence the app goes through.
 *
 * The app is built for glibc 2.13, soft-float ABI (arm-fsl-linux-gnueabi),
 * so this is compiled with -mfloat-abi=softfp, without the host's libc
 * headers, and linked against the device's own libc, libdl and libpthread
 * (from the assembled rootfs) so it records them as dependencies.
 *
 *   arm-linux-gnueabihf-gcc -O2 -fPIC -shared -nostdlib -mfloat-abi=softfp -marm \
 *       -o libdjsdev.so djsdev.c <rootfs>/lib/libdl.so.2 <rootfs>/lib/libc.so.6 \
 *       <rootfs>/lib/libpthread.so.0
 */
typedef unsigned int size_t;
typedef int ssize_t;
typedef unsigned long pthread_t;
typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_arg(v, t) __builtin_va_arg(v, t)
#define va_end(v) __builtin_va_end(v)

#define RTLD_NEXT ((void *)-1l)
#define O_CREAT 0100
#define MAX_FD 1024
#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define MSG_DONTWAIT 0x40
#define MSG_NOSIGNAL 0x4000
#define SOCK_CLOEXEC 02000000
#define AF_INET 2

extern void *dlsym(void *handle, const char *name);
extern int dladdr(const void *addr, void *info);
extern int socketpair(int domain, int type, int proto, int sv[2]);
extern int listen(int fd, int backlog);
extern int shutdown(int fd, int how);
extern int accept(int fd, void *addr, unsigned *len);
extern int accept4(int fd, void *addr, unsigned *len, int flags);
extern int atoi(const char *s);
struct timespec { long tv_sec; long tv_nsec; };
extern int clock_gettime(int clock, struct timespec *ts);
extern int ftruncate(int fd, long len);
extern int munmap(void *addr, size_t len);
extern char *strrchr(const char *s, int c);
extern int *__errno_location(void);
extern void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int socket(int domain, int type, int proto);
int bind(int fd, const void *addr, unsigned len);
int setsockopt(int fd, int level, int name, const void *val, unsigned len);
int close(int fd);
#define O_CLOEXEC 02000000
int open(const char *path, int flags, ...);
ssize_t read(int fd, void *buf, size_t n);
extern ssize_t recv(int fd, void *buf, size_t n, int flags);
extern ssize_t send(int fd, const void *buf, size_t n, int flags);
extern int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
extern int pthread_detach(pthread_t t);
typedef struct { int opaque[6]; } pthread_mutex_t;    /* glibc on 32-bit ARM. All zero is the default mutex */
extern int pthread_mutex_lock(pthread_mutex_t *m);
extern int pthread_mutex_unlock(pthread_mutex_t *m);
typedef union { long long align; int opaque[12]; } pthread_cond_t;  /* glibc on 32-bit ARM, 8-aligned. All zero is the default */
extern int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
extern int pthread_cond_signal(pthread_cond_t *c);
extern void *malloc(size_t n);
extern void free(void *p);
extern int usleep(unsigned int us);
extern size_t strlen(const char *s);
extern int access(const char *path, int mode);
extern int system(const char *command);
extern int fprintf(void *stream, const char *fmt, ...);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, size_t n);
extern char *strstr(const char *h, const char *n);
extern char *getenv(const char *name);
extern int mkfifo(const char *path, unsigned mode);
extern void *fopen(const char *path, const char *mode);
extern char *fgets(char *s, int n, void *stream);
extern int sscanf(const char *s, const char *fmt, ...);
extern size_t fwrite(const void *p, size_t size, size_t n, void *stream);
extern int fclose(void *stream);
extern int rename(const char *from, const char *to);
extern size_t fread(void *p, size_t size, size_t n, void *stream);
extern int fseek(void *stream, long off, int whence);
/* From libX11, which the app has loaded. Never called in its child processes. */
extern int XSendEvent(void *dpy, unsigned long win, int propagate, long mask, void *event);
extern int XFlush(void *dpy);
extern unsigned long XInternAtom(void *dpy, const char *name, int only_if_exists);
extern unsigned char XKeysymToKeycode(void *dpy, unsigned long keysym);
extern void XLockDisplay(void *dpy);
extern void XUnlockDisplay(void *dpy);
extern void *memcpy(void *d, const void *s, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);
extern void *memset(void *d, int c, size_t n);
extern void *stderr;

#include "network.h"

/* (Divisions are by constants and 32 bits wide: there is no libgcc here.) */
static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(1 /* CLOCK_MONOTONIC */, &ts);
    return ts.tv_sec * 1000000ll + (unsigned long)ts.tv_nsec / 1000;
}

/* What each device is backed by. */
enum { DEV_ZERO, DEV_SOCK, DEV_SPI, DEV_MSG, DEV_FB, DEV_SNDCTL, DEV_SNDMIDI, DEV_SPIDEV, DEV_GPIO };

/* The kernel the app is built for: the unit's own, or Linux 6.12, whose
 * devices are in linux612.h. A process keeps the one it started under. */
enum { ANY_KERNEL, STOCK_KERNEL, LINUX_612 };

static int k612(void)
{
    static int kernel;

    if (!kernel) {
        const char *name = getenv("BOOTMENU_KERNEL");

        kernel = name && !strcmp(name, "6.12") ? LINUX_612 : STOCK_KERNEL;
    }
    return kernel == LINUX_612;
}

static const struct {
    const char *path;
    int kind, kernel;
} FAKE_DEVS[] = {
    { "/dev/backlight", DEV_ZERO, STOCK_KERNEL },
    { "/dev/gpiodrv", DEV_ZERO, STOCK_KERNEL },       /* polled ~500x/s */
    { "/dev/subucom_spi0.0", DEV_SPI, STOCK_KERNEL }, /* panel MCU, update mode (the updater) */
    { "/dev/subucom_spi0.1", DEV_SPI, STOCK_KERNEL }, /* panel MCU */
    { "/dev/cdc_spi2.0", DEV_SPI, STOCK_KERNEL },     /* codec link, same ioctl set */
    { "/dev/din_midi", DEV_SOCK, STOCK_KERNEL },
    { "/dev/ttymxc1", DEV_SOCK, STOCK_KERNEL },
    { "/proc/udev_usb1", DEV_MSG, STOCK_KERNEL },     /* USB drive mounted / unmounted */
    { "/proc/udev_usbctn1", DEV_MSG, STOCK_KERNEL },  /* USB port: connect / disconnect */
    { "/dev/fb0", DEV_FB, ANY_KERNEL },               /* the frame buffer, for apps that draw to it */
    { "/dev/snd/controlC31", DEV_SNDCTL, ANY_KERNEL },  /* the DIN MIDI card, see "The DIN MIDI port" */
    { "/dev/snd/midiC31D0", DEV_SNDMIDI, ANY_KERNEL },
    { "/dev/spidev0.1", DEV_SPIDEV, LINUX_612 },      /* panel MCU */
    { "/dev/spidev2.0", DEV_SPIDEV, LINUX_612 },      /* the touch strip's chip */
    { "/dev/gpiochip0", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip1", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip2", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip3", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip4", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip5", DEV_GPIO, LINUX_612 },
    { "/dev/gpiochip6", DEV_GPIO, LINUX_612 },
    { 0, 0, 0 },
};
#define GPIODRV 1
#define SNDCTL 10            /* FAKE_DEVS[] entries */
#define SNDMIDI 11

/* SUBUCOM_IOC_* (subucom_spi.h): type 'p', nr below. _IOR reads, _IOW writes. */
#define SPI_FRAME 128
enum { NR_MESSAGE, NR_TIMER_STATUS, NR_TIMER_INTERVAL, NR_BITS_PER_WORD, NR_RX_BYTES,
       NR_UPDATE_DUMMY, NR_GPIO_LEVEL, NR_GPIO_NUM, NR_RD_ENDIAN, NR_WR_ENDIAN };

typedef struct {
    const char *name;
    int fd, peer;
    volatile int on;
    unsigned interval, rx_bytes, gpio_num;
    unsigned mode, speed;          /* spidev's */
    unsigned short bits_per_word;
    unsigned char endian;
    unsigned char tx[SPI_FRAME];   /* the frame the app asked to send */
    unsigned char rx[SPI_FRAME];   /* the reply read() returns */
    unsigned char last_logged[SPI_FRAME];
    unsigned long frames, tx_changes;
    int thread;
} Spi;

static const char *fake_name[MAX_FD];
static int fake_peer[MAX_FD];
static Spi *fake_spi[MAX_FD];
static Spi spis[4];
static int nspis;
static int gpio_logged;
/*
 * The message queues /proc/udev_usb1 (a drive mounted / unmounted) and
 * /proc/udev_usbctn1 (something connected to / disconnected from the USB
 * port). In Pioneer's kernel (fs/proc/udev_usb.c, udev_usbctn.c) each is one
 * queue for the whole system: every write() is a message, kept until a read()
 * takes it, whoever wrote it and however late the reader opens. A message
 * beginning with '0' empties the queue. udev writes to them from a shell
 * (12-usb-memory-auto-mount.rules: "mount <path>", after the stick's
 * autoexec, 75-usb-caution.rules: "connect"), the app reads them
 * (UsbMountManager), and writes to the first itself ("do_umount
 * ..." for USB STOP). A new app started while a stick is in is told nothing
 * unless someone writes to the queue again.
 *
 * Here a queue is a file every process under this shim shares
 * (/tmp/djsdev-udev_usb1.q), each message preceded by a newline, with how
 * much of it the app has taken beside it (.pos). A process that opens the
 * queue only to write (udev's shell: busybox's echo writes from inside libc,
 * past write() here) gets that file itself, opened to append, a newline
 * already written. The app reads one end of a socket pair, so that it can
 * poll it. A thread in the app hands it the queue's new messages while it
 * has the queue open. run.sh empties the queues at each start, and init.sh
 * writes what udev would, for a stick in at power-on or plugged in later.
 */
#define USB_PATH "/media/usb1/sda1"
#define QUEUES 2
#define O_WRONLY 01
#define O_APPEND 02000

static const char *const QUEUE_DEV[QUEUES] = { "/proc/udev_usb1", "/proc/udev_usbctn1" };
static const char *const QUEUE_FILE[QUEUES] = { "/tmp/djsdev-udev_usb1.q", "/tmp/djsdev-udev_usbctn1.q" };
static const char *const QUEUE_POS[QUEUES] = { "/tmp/djsdev-udev_usb1.pos", "/tmp/djsdev-udev_usbctn1.pos" };
static int queue_fd[QUEUES] = { -1, -1 };     /* the app's reading descriptor */
static int queue_started[QUEUES];

static int queue_of(const char *dev)
{
    int q;

    for (q = 0; q < QUEUES; q++) {
        if (dev && !strcmp(dev, QUEUE_DEV[q])) {
            return q;
        }
    }
    return -1;
}

/* A message written by the app (through write()). */
static void queue_put(int q, const char *msg, size_t n)
{
    void *f;

    fprintf(stderr, "[djsdev] %s <- \"%.*s\"\n", QUEUE_DEV[q], (int)n, msg);
    if ((f = fopen(QUEUE_FILE[q], "a"))) {
        fwrite("\n", 1, 1, f);
        fwrite(msg, 1, n, f);
        fclose(f);
    }
}

/* Hands the app what has been written since it last read. A message
 * beginning with '0' empties the queue: neither it nor what was waiting
 * before it is handed on. */
static void queue_take(int q)
{
    char buf[4096], *m, *from, *end;
    int pos = 0, n;
    void *f;

    if ((f = fopen(QUEUE_POS[q], "r"))) {
        if (fgets(buf, sizeof(buf), f)) {
            pos = atoi(buf);
        }
        fclose(f);
    }
    if (!(f = fopen(QUEUE_FILE[q], "r"))) {
        return;
    }
    fseek(f, pos, 0);
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n <= 0) {
        return;
    }
    buf[n] = 0;
    end = buf + n;
    from = buf;
    for (m = buf; m < end; m++) {
        if (*m == '\n' && m[1] == '0') {
            from = m + 1;
            while (from < end && *from != '\n') {
                from++;
            }
        }
    }
    for (m = from; m < end; m = from) {
        while (m < end && *m == '\n') {
            m++;
        }
        for (from = m; from < end && *from != '\n'; from++) {
        }
        if (from > m && queue_fd[q] >= 0) {
            send(fake_peer[queue_fd[q]], m, from - m, MSG_DONTWAIT);
            fprintf(stderr, "[djsdev] %s -> app \"%.*s\"\n", QUEUE_DEV[q], (int)(from - m), m);
        }
    }
    if ((f = fopen(QUEUE_POS[q], "w"))) {
        fprintf(f, "%d\n", pos + n);
        fclose(f);
    }
}

static void *queue_thread(void *arg)
{
    int q = (int)(long)arg;

    for (;;) {
        if (queue_fd[q] >= 0) {
            queue_take(q);
        }
        usleep(100000);
    }
    return 0;
}

static ssize_t (*real_read)(int, void *, size_t);
static ssize_t (*real_write)(int, const void *, size_t);

static int fake_match(const char *path)
{
    int i;

    if (!path || (strncmp(path, "/dev/", 5) && strncmp(path, "/proc/udev_", 11))) {
        return -1;
    }
    for (i = 0; FAKE_DEVS[i].path; i++) {
        if (!strcmp(path, FAKE_DEVS[i].path)) {
            return FAKE_DEVS[i].kernel && (FAKE_DEVS[i].kernel == LINUX_612) != k612() ? -1 : i;
        }
    }
    return -1;
}

/* Hex dump of up to 128 bytes, 32 per line. */
static void dump(const char *tag, const unsigned char *p, unsigned int n)
{
    unsigned int i;

    if (n > SPI_FRAME) {
        n = SPI_FRAME;
    }
    for (i = 0; i < n; i++) {
        if (i % 32 == 0) {
            fprintf(stderr, "%s%s+%02x:", i ? "\n" : "", tag, i);
        }
        fprintf(stderr, " %02x", p[i]);
    }
    fprintf(stderr, "\n");
}

static const char *fake_fd(int fd)
{
    return fd >= 0 && fd < MAX_FD ? fake_name[fd] : 0;
}

/*
 * What a stand-in descriptor shows in /proc/<pid>/fd. On the unit a program
 * there reads as its device ("/dev/subucom_spi0.1"), and others look for it
 * that way: a stick's boot menu waits until the official app holds the
 * panel before it stops it. Here the panel is one end of a socket pair and
 * the frame buffer a file in /tmp. So each process notes the socket of a
 * device it opens in /tmp/.djsdev-dev, by its inode, and readlink() or
 * readlinkat() of an entry under /proc, in any process under this shim,
 * answers with the device. A note stays while any descriptor of the process
 * that opened it (a copy made by dup() too) still has the socket.
 */
#define DEV_NOTES "/tmp/.djsdev-dev"
#define FB_FILE "/tmp/djsdev-fb0"
#define AT_FDCWD (-100)
extern int mkdir(const char *path, unsigned mode);
extern int unlink(const char *path);
extern int getpid(void);
extern char *getcwd(char *buf, size_t size);
static ssize_t (*real_readlink)(const char *, char *, size_t);
static ssize_t (*real_readlinkat)(int, const char *, char *, size_t);

/* The note's path for the socket behind fd (or the link's text "socket:[n]"), 0 if it is no socket. */
static int dev_note_path(const char *link, char *path, unsigned size)
{
    unsigned n = 0, i;
    const char *p;

    if (strncmp(link, "socket:[", 8)) {
        return 0;
    }
    memcpy(path, DEV_NOTES "/", sizeof(DEV_NOTES));
    n = sizeof(DEV_NOTES);
    for (p = link + 8, i = 0; *p >= '0' && *p <= '9' && n + 1 < size && i < 12; p++, i++) {
        path[n++] = *p;
    }
    path[n] = 0;
    return i > 0;
}

static int fd_link(int fd, char *buf, unsigned size)
{
    char proc[32];
    char digits[12];
    int i = 0, n;
    unsigned k;

    if (!real_readlink) {
        real_readlink = dlsym(RTLD_NEXT, "readlink");
    }
    if (fd < 0) {
        buf[0] = 0;
        return -1;
    }
    do {
        digits[i++] = '0' + fd % 10;
        fd /= 10;
    } while (fd && i < 11);
    memcpy(proc, "/proc/self/fd/", 14);
    for (k = 14; i > 0; k++) {
        proc[k] = digits[--i];
    }
    proc[k] = 0;
    n = real_readlink(proc, buf, size - 1);
    buf[n > 0 ? n : 0] = 0;
    return n;
}

static void dev_note(int fd, const char *device, int add)
{
    char link[64], other[64], path[64];
    void *f;
    int k;

    if (fd_link(fd, link, sizeof(link)) <= 0 || !dev_note_path(link, path, sizeof(path))) {
        return;
    }
    if (!add) {
        for (k = 0; k < MAX_FD; k++) {
            if (k != fd && fd_link(k, other, sizeof(other)) > 0 && !strcmp(other, link)) {
                return;         /* a copy still has it */
            }
        }
        unlink(path);
        return;
    }
    mkdir(DEV_NOTES, 0777);
    f = fopen(path, "we");
    if (f) {
        fwrite(device, 1, strlen(device), f);
        fclose(f);
    }
}

/* Whether path, taken from dir as readlinkat() takes it, is under /proc. */
static int in_proc(int dir, const char *path)
{
    char base[64];

    if (!path) {
        return 0;
    }
    if (path[0] == '/') {
        return !strncmp(path, "/proc/", 6);
    }
    if (dir == AT_FDCWD) {
        if (!getcwd(base, sizeof(base))) {
            return 0;
        }
    } else if (fd_link(dir, base, sizeof(base)) <= 0) {
        return 0;
    }
    return !strcmp(base, "/proc") || !strncmp(base, "/proc/", 6);
}

/* readlinkat() as the unit answers it: a stand-in under /proc reads as its device. */
static ssize_t dev_readlinkat(int dir, const char *path, char *buf, size_t size)
{
    char link[256], note[64], name[64];
    const char *text = link;
    ssize_t r;
    size_t n;
    void *f;

    if (!real_readlinkat) {
        real_readlinkat = dlsym(RTLD_NEXT, "readlinkat");
    }
    r = real_readlinkat(dir, path, link, sizeof(link) - 1);
    if (r < 0 || (size_t)r >= sizeof(link) - 1) {
        return r < 0 ? r : real_readlinkat(dir, path, buf, size);     /* too long to be one of ours */
    }
    link[r] = 0;
    n = r;
    if (in_proc(dir, path)) {
        if (!strcmp(link, FB_FILE)) {
            text = "/dev/fb0";
        } else if (dev_note_path(link, note, sizeof(note)) && (f = fopen(note, "re"))) {
            size_t got = fread(name, 1, sizeof(name) - 1, f);

            fclose(f);
            name[got] = 0;
            if (got) {
                text = name;
            }
        }
        n = strlen(text);
    }
    if (n > size) {
        n = size;
    }
    memcpy(buf, text, n);
    return n;
}

ssize_t readlink(const char *path, char *buf, size_t size)
{
    return dev_readlinkat(AT_FDCWD, path, buf, size);
}

ssize_t readlinkat(int dir, const char *path, char *buf, size_t size)
{
    return dev_readlinkat(dir, path, buf, size);
}

/*
 * A line for the virtual deck's status bar while something starts that shows
 * nothing yet: /tmp/djsdev-status, which scripts/guest/init.sh writes when a
 * stick's boot menu is on its way. The first screen drawn (through X or the
 * frame buffer) by any process but the app init.sh started (its pid is in
 * /tmp/djsdev-status-app), so the menu or what it starts, clears it.
 */
#define STATUS_FILE "/tmp/djsdev-status"

static void status_drawn(void)
{
    static int checked;
    char pid[16];
    size_t n = 0;
    void *f;

    if (checked) {
        return;
    }
    checked = 1;
    f = fopen(STATUS_FILE "-app", "re");
    if (f) {
        n = fread(pid, 1, sizeof(pid) - 1, f);
        fclose(f);
    }
    pid[n] = 0;
    if (atoi(pid) != getpid() && !unlink(STATUS_FILE)) {
        fprintf(stderr, "[djsdev] status line cleared: something else has drawn\n");
    }
}

/* CRC-16/X-25 (reflected 0x1021, init 0xFFFF, xorout 0xFFFF): what the app
 * puts at bytes 0x7C-0x7D of a panel frame, over bytes 0..0x7B. */
static unsigned short crc_x25(const unsigned char *p, unsigned n)
{
    unsigned short c = 0xFFFF;
    int b;

    while (n--) {
        c ^= *p++;
        for (b = 0; b < 8; b++) {
            c = c & 1 ? (c >> 1) ^ 0x8408 : c >> 1;
        }
    }
    return c ^ 0xFFFF;
}

/*
 * The panel's input state, as the frame the panel MCU sends
 * (the app's handlers of the panel's data, of its buttons and of its
 * encoders):
 *
 *   0x00        identifier 0x01
 *   0x01-0x06   buttons, one bit each (46 button ids), plus
 *               byte 1 bit 1 = main encoder push, byte 6 bit 0 = a switch
 *   0x08-0x12   encoders 1-6: 16-bit counters (the app takes differences)
 *   0x14        encoder 0, the main rotary selector: 16-bit counter
 *   0x16-0x35   pads 0-15, first 16-bit value: how hard, 0-1023. The app
 *               scales it by the pad's calibration (/root/data/
 *               PadCalibration.xml, 217-454: the reading where a hit
 *               begins). Full velocity is near 840 with the one run.sh makes
 *   0x36-0x55   pads 0-15, second 16-bit value: above 59 while it is held
 *   0x56, 0x58  tempo slider: the centre's reference, and the position
 *               (0 the - end, 1023 the + end)
 *   0x5A        FX LEVEL/DEPTH, 0-1023
 *   0x5C        another 0-1023 reading (pot 0, linearised by a table)
 *   0x5E, 0x60  the screen's touch panel, raw x and y
 *   0x7C        CRC-16/X-25 of bytes 0..0x7B
 *
 * It is changed by keys in the app's window (XNextEvent below) and by
 * commands written to the pipe /tmp/djspanel (panel_thread).
 */
static volatile unsigned char panel[SPI_FRAME];
static volatile int strip_at = -1;      /* the touch strip: 0-127, or -1 when not touched */
typedef struct {
    unsigned char encoder[7];      /* selector, then the six parameter knobs */
    unsigned char pressure, contact;
    unsigned char big_endian, interval_ms;
    unsigned char touch;           /* the screen's touch panel: raw x, then raw y */
} PanelProfile;

#ifndef DJSDEV_SP16
#define DJSDEV_SP16 0
#endif

#if DJSDEV_SP16
static const PanelProfile panel_profile = {{0x3C, 0x30, 0x32, 0x34, 0x36, 0x38, 0x3A}, 0x06, 0x3F, 1, 3, 0x2C};
#else
static const PanelProfile panel_profile = {{0x14, 0x08, 0x0A, 0x0C, 0x0E, 0x10, 0x12}, 0x16, 0x36, 0, 0, 0x5E};
#endif

static void panel_bit(unsigned byte, unsigned bit, int on)
{
    if (byte < 0x7C && bit < 8) {
        if (on) {
            panel[byte] |= 1u << bit;
        } else {
            panel[byte] &= ~(1u << bit);
        }
    }
}

/* A frame is taken whole (spi_reply), so a 16-bit value, or a pad's two,
 * must not be caught half written: the app would take a pad going to 900 as
 * a hit at 132. */
static volatile int panel_busy;

static void panel_lock(void)
{
    while (__sync_lock_test_and_set(&panel_busy, 1)) {
    }
}

static void panel_unlock(void)
{
    __sync_lock_release(&panel_busy);
}

static void panel_word(unsigned off, int value)
{
    if (off < 0x7B) {
        unsigned high = !panel_profile.big_endian;
        panel[off + 1 - high] = value & 0xFF;
        panel[off + high] = (value >> 8) & 0xFF;
    }
}

/*
 * A touch on the screen for an app that reads the panel's touch words, as
 * the unit's own apps can: one that draws without X gets no mouse events.
 * The point is turned into the raw reading the factory calibration maps to
 * it (x from 940 at the screen's left, y from 87 at its top), and a finger
 * lifted reads (0, 0). kind: 1 press, 2 move, 0 release, as x_touch takes.
 * The reading stays inside the rectangle app-template v2 takes as a contact
 * (45-967, 45-908): with the factory calibration the screen's outer edge,
 * about 20 pixels at the sides and 24 at the bottom, is out of reach, as it
 * would be on a unit. A touch is held for at least 100 ms, so that a quick
 * click still lasts the few steady frames a reader waits for, and a press is
 * shown at least 40 ms after the last lift, a couple of the app's frames, so
 * that two quick taps stay two. The caller, the deck link's reader, also takes
 * the input's sound, so it never waits: it queues the touches, and one thread
 * of their own plays them in order, waiting where those times ask.
 */
#define TOUCH_HOLD_US 100000
#define TOUCH_GAP_US 40000
#define TOUCH_QUEUE 64

struct touch_event {
    int kind, rx, ry;
};

static struct touch_event touch_queue[TOUCH_QUEUE];
static unsigned touch_head, touch_tail;  /* under touch_lock: read at head, written at tail */
static pthread_mutex_t touch_lock;
static pthread_cond_t touch_more;
static int touch_started;               /* under touch_lock: the thread is running */

static void touch_raw(int rx, int ry)
{
    panel_lock();
    panel_word(panel_profile.touch, rx);
    panel_word(panel_profile.touch + 2, ry);
    panel_unlock();
}

static void touch_wait_until(long long when)
{
    long long wait = when - now_us();

    if (wait > 0) {
        usleep((unsigned)wait);
    }
}

static void *touch_player(void *arg)
{
    int down = 0;
    long long pressed_us = 0, lifted_us = 0;

    (void)arg;
    for (;;) {
        struct touch_event e;

        pthread_mutex_lock(&touch_lock);
        while (touch_head == touch_tail) {
            pthread_cond_wait(&touch_more, &touch_lock);
        }
        e = touch_queue[touch_head % TOUCH_QUEUE];
        touch_head++;
        pthread_mutex_unlock(&touch_lock);
        if (e.kind == 1) {
            if (!down) {
                touch_wait_until(lifted_us + TOUCH_GAP_US);
                touch_raw(e.rx, e.ry);
                pressed_us = now_us();      /* held from when the app can see it */
                down = 1;
            } else {
                touch_raw(e.rx, e.ry);
            }
        } else if (e.kind == 2) {
            if (down) {
                touch_raw(e.rx, e.ry);
            }
        } else if (down) {
            touch_wait_until(pressed_us + TOUCH_HOLD_US);
            touch_raw(0, 0);
            lifted_us = now_us();
            down = 0;
        }
    }
    return 0;
}

static void panel_touch(int kind, int x, int y)
{
    struct touch_event e;
    unsigned used;
    pthread_t t;

    e.kind = kind;
    e.rx = e.ry = 0;
    if (kind != 0) {
        x = x < 1 ? 0 : x > 800 ? 799 : x - 1;     /* the screen copy is drawn at (1, 1) */
        y = y < 1 ? 0 : y > 480 ? 479 : y - 1;
        e.rx = 940 - (x - 40) * 868 / 720;
        e.ry = 87 + (y - 29) * 779 / 405;
        e.rx = e.rx < 45 ? 45 : e.rx > 967 ? 967 : e.rx;
        e.ry = e.ry < 45 ? 45 : e.ry > 908 ? 908 : e.ry;
    }
    pthread_mutex_lock(&touch_lock);
    if (!touch_started) {
        if (pthread_create(&t, 0, touch_player, 0)) {
            pthread_mutex_unlock(&touch_lock);
            touch_raw(0, 0);
            return;
        }
        pthread_detach(t);
        touch_started = 1;
    }
    used = touch_tail - touch_head;
    if (kind == 2 && used && touch_queue[(touch_tail - 1) % TOUCH_QUEUE].kind == 2) {
        touch_queue[(touch_tail - 1) % TOUCH_QUEUE] = e;     /* a waiting move is overtaken by this one */
    } else if (kind == 0 ? used < TOUCH_QUEUE : used < TOUCH_QUEUE - 1) {   /* a release always has room */
        touch_queue[touch_tail % TOUCH_QUEUE] = e;
        touch_tail++;
        pthread_cond_signal(&touch_more);
    }
    pthread_mutex_unlock(&touch_lock);
}

static void panel_enc(unsigned n, int delta)
{
    if (n < 7) {
        unsigned off = panel_profile.encoder[n];
        unsigned high = !panel_profile.big_endian;

        panel_lock();
        panel_word(off, (short)(panel[off + 1 - high] | panel[off + high] << 8) + delta);
        panel_unlock();
    }
}

/*
 * A copy of the screen. The app draws only with XPutImage (an 800x480
 * image, 24 bits per pixel, in strips), so every blit is also copied here, and the "shot" command writes
 * the copy to /tmp/djsshot.raw: "DJS1", width, height (LE32 each), then
 * width*height*4 bytes of BGRX. tools/shot.py turns that into a PNG.
 */
#define SHOT_W 1024
#define SHOT_H 768
static unsigned char shot[SHOT_W * SHOT_H * 4];
static int shot_w, shot_h;
/* Guards shot and dirty_y0/y1. A mutex, not a spinlock: under qemu a thread
 * that waits for a large copy must sleep, not spin. */
static pthread_mutex_t shot_lock;
static int dirty_y0 = SHOT_H, dirty_y1;   /* rows drawn since the deck was last sent them */
static unsigned char sent[SHOT_W * SHOT_H * 4];   /* the sender's copy of shot: whole frames */
static void *x_dpy;          /* the app's display and window, for x_click() */
static unsigned long x_win;
static int power_ms;         /* DJSDEV_POWER_PULSE: ms since the first draw. -1 once released */

int XPutImage(void *dpy, unsigned long d, void *gc, void *image, int sx, int sy, int dx, int dy,
              unsigned w, unsigned h)
{
    static int (*real)(void *, unsigned long, void *, void *, int, int, int, int, unsigned, unsigned);
    const int *im = image;   /* XImage: width, height, xoffset, format, data, ..., [10] bytes_per_line, [11] bits_per_pixel */
    unsigned y;

    static int logged;

    if (!real) {
        real = dlsym(RTLD_NEXT, "XPutImage");
    }
    x_dpy = dpy;
    if (w >= 400 && h >= 4) {
        status_drawn();
    }
    x_win = d;
    if (im && logged < 4) {
        logged++;
        fprintf(stderr, "[djsdev] XPutImage image %dx%d depth %d bpp %d stride %d, src %d,%d dst %d,%d size %ux%u\n",
                im[0], im[1], im[9], im[11], im[10], sx, sy, dx, dy, w, h);
    }
    if (im && (im[11] == 32 || im[11] == 24) && im[4] && sx >= 0 && sy >= 0 && dx >= 0 && dy >= 0 &&
        dx + (int)w <= SHOT_W && dy + (int)h <= SHOT_H && sx + (int)w <= im[0] && sy + (int)h <= im[1]) {
        const unsigned char *src = (const unsigned char *)im[4];
        unsigned bpp = im[11] / 8, x;

        /* The app's images are 800x480, 24 bits per pixel (B, G, R). */
        pthread_mutex_lock(&shot_lock);
        for (y = 0; y < h; y++) {
            const unsigned char *s = src + (sy + y) * im[10] + sx * bpp;
            unsigned char *o = shot + ((dy + y) * SHOT_W + dx) * 4;

            for (x = 0; x < w; x++, s += bpp, o += 4) {
                o[0] = s[0];
                o[1] = s[1];
                o[2] = s[2];
                o[3] = 0xFF;
            }
        }
        if (dx + (int)w > shot_w) {
            shot_w = dx + w;
        }
        if (dy + (int)h > shot_h) {
            shot_h = dy + h;
        }
        if (dy < dirty_y0) {
            dirty_y0 = dy;
        }
        if (dy + (int)h > dirty_y1) {
            dirty_y1 = dy + h;
        }
        pthread_mutex_unlock(&shot_lock);
    }
    return real(dpy, d, gc, image, sx, sy, dx, dy, w, h);
}

/* The app's display and window, noted from its XPutImage calls, so that
 * "click" can send it a mouse press and release (the touchscreen arrives as
 * mouse events on the real unit too). Coordinates are those of a screenshot. */
static void x_click(int x, int y, int button)
{
    int ev[24];
    int press;

    if (!x_dpy) {
        return;
    }
    for (press = 1; press >= 0; press--) {
        memset(ev, 0, sizeof(ev));
        ev[0] = press ? 4 : 5;          /* ButtonPress / ButtonRelease */
        ev[2] = 1;                      /* send_event */
        ev[3] = (int)x_dpy;
        ev[4] = (int)x_win;             /* window */
        ev[8] = x;
        ev[9] = y;
        ev[10] = x;
        ev[11] = y;
        ev[12] = press ? 0 : 0x100 << (button - 1);   /* state: ButtonNMask on release */
        ev[13] = button;
        ev[14] = 1;                     /* same_screen */
        XLockDisplay(x_dpy);
        XSendEvent(x_dpy, x_win, 1, press ? 4 : 8, ev);   /* ButtonPressMask / ButtonReleaseMask */
        XFlush(x_dpy);
        XUnlockDisplay(x_dpy);
        usleep(120000);
    }
}

/* A key of a keyboard, pressed and released: "key <keysym>" (0xff08 is
 * BackSpace, 0xff51 Left, 0xff53 Right). The unit has no keyboard, but the
 * app's text fields take one. */
static void x_key(unsigned long keysym)
{
    int ev[24];
    int press;
    unsigned code;

    if (!x_dpy) {
        return;
    }
    XLockDisplay(x_dpy);
    code = XKeysymToKeycode(x_dpy, keysym);
    XUnlockDisplay(x_dpy);
    fprintf(stderr, "[djsdev] key %#lx: keycode %u\n", keysym, code);
    if (!code) {
        return;
    }
    for (press = 1; press >= 0; press--) {
        memset(ev, 0, sizeof(ev));
        ev[0] = press ? 2 : 3;          /* KeyPress / KeyRelease */
        ev[2] = 1;                      /* send_event */
        ev[3] = (int)x_dpy;
        ev[4] = (int)x_win;
        ev[13] = code;
        ev[14] = 1;                     /* same_screen */
        XLockDisplay(x_dpy);
        XSendEvent(x_dpy, x_win, 1, press ? 1 : 2, ev);   /* KeyPressMask / KeyReleaseMask */
        XFlush(x_dpy);
        XUnlockDisplay(x_dpy);
        usleep(60000);
    }
}

/* One step of a touch: kind 1 press, 2 move (held), 0 release. */
static void x_touch(int kind, int x, int y)
{
    int ev[24];

    if (!x_dpy) {
        return;
    }
    memset(ev, 0, sizeof(ev));
    ev[0] = kind == 1 ? 4 : kind == 2 ? 6 : 5;   /* ButtonPress / MotionNotify / ButtonRelease */
    ev[2] = 1;
    ev[3] = (int)x_dpy;
    ev[4] = (int)x_win;
    ev[8] = x;
    ev[9] = y;
    ev[10] = x;
    ev[11] = y;
    ev[12] = kind == 1 ? 0 : 0x100;              /* Button1Mask */
    ev[13] = kind == 2 ? 0 : 1;                  /* button (is_hint for a motion) */
    ev[14] = 1;
    XLockDisplay(x_dpy);
    /* ButtonPressMask / PointerMotionMask | Button1MotionMask | ButtonMotionMask / ButtonReleaseMask */
    XSendEvent(x_dpy, x_win, 1, kind == 1 ? 4 : kind == 2 ? 0x2140 : 8, ev);
    XFlush(x_dpy);
    XUnlockDisplay(x_dpy);
}

/* What the window's close button sends the app, for checking that the app
 * no longer acts on it (XNextEvent below). */
static void x_close(void)
{
    int ev[24];

    if (!x_dpy) {
        return;
    }
    memset(ev, 0, sizeof(ev));
    ev[0] = 33;                         /* ClientMessage */
    ev[2] = 1;
    ev[3] = (int)x_dpy;
    ev[4] = (int)x_win;
    XLockDisplay(x_dpy);
    ev[5] = (int)XInternAtom(x_dpy, "WM_PROTOCOLS", 0);
    ev[6] = 32;
    ev[7] = (int)XInternAtom(x_dpy, "WM_DELETE_WINDOW", 0);
    XSendEvent(x_dpy, x_win, 0, 0, ev);
    XFlush(x_dpy);
    XUnlockDisplay(x_dpy);
}

static void shot_write(void)
{
    void *f;
    unsigned char *copy;
    int hdr[2], y;

    /* A copy taken while nothing draws, written after. */
    pthread_mutex_lock(&shot_lock);
    hdr[0] = shot_w;
    hdr[1] = shot_h;
    copy = malloc(hdr[0] * hdr[1] * 4 + 1);
    if (copy) {
        for (y = 0; y < hdr[1]; y++) {
            memcpy(copy + y * hdr[0] * 4, shot + y * SHOT_W * 4, hdr[0] * 4);
        }
    }
    pthread_mutex_unlock(&shot_lock);
    if (!copy) {
        return;
    }
    f = fopen("/tmp/djsshot.tmp", "w");
    if (!f) {
        free(copy);
        return;
    }
    fwrite("DJS1", 1, 4, f);
    fwrite(hdr, 4, 2, f);
    fwrite(copy, 4, hdr[0] * hdr[1], f);
    free(copy);
    fclose(f);
    rename("/tmp/djsshot.tmp", "/tmp/djsshot.raw");
}

/* Commands, one per line, written to /tmp/djspanel (in the rootfs):
 *   bit <byte> <bit> <0|1>     set one button bit
 *   tap <byte> <bit>           press it for 150 ms
 *   enc <0-6> <delta>          turn an encoder
 *   pad <0-15> <a> <b>         a pad's two values
 *   word <offset> <value>      any 16-bit field
 *   byte <offset> <value>      any byte
 *   strip <0-127 | -1>         touch the strip there / let it go
 *   wmclose                    what the window's close button sends (ignored)
 *   shot                       write the screen copy to /tmp/djsshot.raw
 *   click <x> <y> [button]     mouse press and release at screenshot coordinates
 *   usb <0|1>                  unplug / plug the USB drive
 *   out <0-3>                  SP-16: the pair the master stream carries
 *                              (MAIN, OUT 3-4, OUT 5-6, OUT 7-8)
 */
static volatile int sp16_out;     /* out: 0 MAIN, 1-3 OUT 3-4, 5-6, 7-8 */

static void panel_command(const char *line)
{
    int a = 0, b = 0, c = 0;

    if (!strncmp(line, "shot", 4)) {
        shot_write();
    } else if (!strncmp(line, "wmclose", 7)) {
        x_close();
    } else if (sscanf(line, "touch %i %i %i", &a, &b, &c) == 3) {
        /* A press takes X or the panel, and its moves and release go the same way. */
        static int touch_x = -1;

        if (a == 1 || touch_x < 0) {
            touch_x = x_dpy != 0;
        }
        if (touch_x) {
            x_touch(a, b, c);
        } else {
            panel_touch(a, b, c);
        }
        if (a == 0) {
            touch_x = -1;
        }
        if (a == 2) {
            return;     /* not logged: there are many */
        }
    } else if (sscanf(line, "key %i", &a) == 1) {
        x_key((unsigned long)a);
    } else if (sscanf(line, "click %i %i %i", &a, &b, &c) >= 2) {
        x_click(a, b, c ? c : 1);
    } else if (sscanf(line, "usb %i", &a) == 1) {
        /* A stick plugged in or out: what udev does, which writes to the
         * queues (scripts/guest/init.sh). */
        if (a && access(USB_PATH, 0)) {
            fprintf(stderr, "[djsdev] usb: no %s\n", USB_PATH);
        } else {
            system(a ? "/bin/sh /opt/djsemu/init.sh plug" : "/bin/sh /opt/djsemu/init.sh unplug");
        }
    } else if (sscanf(line, "out %i", &a) == 1 && a >= 0 && a < 4) {
        sp16_out = a;
    } else if (sscanf(line, "bit %i %i %i", &a, &b, &c) == 3) {
        panel_bit(a, b, c);
    } else if (sscanf(line, "tap %i %i", &a, &b) == 2) {
        panel_bit(a, b, 1);
        usleep(150000);
        panel_bit(a, b, 0);
    } else if (sscanf(line, "enc %i %i", &a, &b) == 2) {
        panel_enc(a, b);
    } else if (sscanf(line, "pad %i %i %i", &a, &b, &c) == 3 && a >= 0 && a < 16) {
        panel_lock();
        panel_word(panel_profile.pressure + 2 * a, b);
        panel_word(panel_profile.contact + 2 * a, c);
        panel_unlock();
    } else if (sscanf(line, "strip %i", &a) == 1) {
        strip_at = a < 0 ? -1 : a > 127 ? 127 : a;
        return;         /* not logged: a finger sliding sends many */
    } else if (sscanf(line, "byte %i %i", &a, &b) == 2 && a >= 0 && a < 0x7C) {
        panel[a] = b;
    } else if (sscanf(line, "word %i %i", &a, &b) == 2) {
        panel_lock();
        panel_word(a, b);
        panel_unlock();
    } else {
        fprintf(stderr, "[djsdev] panel command not understood: %s", line);
        return;
    }
    fprintf(stderr, "[djsdev] panel: %s", line);
}

static void *panel_thread(void *arg)
{
    static const char path[] = "/tmp/djspanel";
    char buf[128], line[128];
    unsigned n = 0;
    ssize_t r;
    int fd, k;

    (void)arg;
    mkfifo(path, 0666);
    fd = open(path, 2 /* O_RDWR */ | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[djsdev] no %s: panel commands off\n", path);
        return 0;
    }
    fprintf(stderr, "[djsdev] panel commands on %s\n", path);
    /* Not a stdio stream: a thread waiting in one keeps its lock, and a newer glibc waits for that lock at exit. */
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        for (k = 0; k < r; k++) {
            if (n < sizeof(line) - 1) {
                line[n++] = buf[k];
            }
            if (buf[k] == '\n') {
                line[n] = 0;
                n = 0;
                panel_command(line);
            }
        }
    }
    return 0;
}

/*
 * The virtual deck's link (app/virtual_djs.py): one TCP client at a time on
 * 127.0.0.1:$DJSDEV_PORT (7310). It sends the same command lines as the pipe
 * takes, and is sent, each with an 8-byte header:
 *
 *   'S' 0, y, rows, width (LE16 each)   then rows*width*4 bytes of BGRX:
 *                                       rows of the screen copy that changed
 *   'L' and 7 zeros                     then the 128-byte frame the app sends
 *                                       the panel (the lamps), when it changes
 *   'A' n, frames (LE16), 4 zeros       then frames*8 bytes: output n (0 master,
 *                                       1 headphones), stereo float32 at 44.1 kHz
 *
 *   'P' 0, n (LE16), 4 zeros            then n bytes: the path of the project
 *                                       file the app opened last (a client is
 *                                       told when it connects, and on a change)
 *   'T' 0, n (LE16), 4 zeros            then n bytes: the status line, such as
 *                                       a boot menu on its way (empty when
 *                                       none), to a client that sent the line
 *                                       "status 1", then on a change
 *   'M' 0, n (LE16), 4 zeros            then n bytes an app sent to the DIN
 *                                       MIDI output, to a client that sent
 *                                       the line "midi 1"
 *
 * The line "midiin <hex bytes>" is what arrives at the DIN MIDI input, up to
 * 40 bytes.
 *
 * Besides command lines the deck sends the input's sound: the line
 * "in <frames>" and then frames*4 bytes, stereo 16-bit at 44.1 kHz.
 *
 * A new client is sent the whole screen and the current frame. Up to DECKS
 * clients are served at once (the deck, and a script watching beside it).
 * Each is sent everything, and commands are taken from all.
 */
#define DECKS 4                         /* clients at a time */
static volatile int deck_fd[DECKS] = { -1, -1, -1, -1 };
static volatile int deck_fresh[DECKS];  /* just connected: owed the whole screen */

/* The two outputs (0 master, 1 headphones), as the app writes them: stereo
 * float frames in rings the audio thread fills (audio_put) and the deck
 * link's sender empties. And the input: stereo 16-bit frames the deck sends,
 * which the app's read takes (snd_pcm_readi). */
static volatile int pace_ppm;           /* the deck's correction of the sound's pace, see audio_put() */
#define RING_FRAMES 16384               /* a power of two. 370 ms */
static float ring[2][RING_FRAMES * 2];
static volatile unsigned ring_w[2], ring_r[2];
static short in_ring[RING_FRAMES * 2];
static volatile unsigned in_w, in_r;
static int in_delay = -1;               /* DJSDEV_IN_DELAY, see snd_pcm_readi() */
static unsigned in_step;                /* counts the reads, for the slight resample */
static Spi *panel_spi;

/* The project file the app opened last (a path ending in .prj, read), noted
 * by open_common() and told to the clients by the sender. */
static char project_path[512];
static volatile unsigned project_seq;
static unsigned project_told[DECKS];

/* The status line (STATUS_FILE), read by the sender now and then, and told to each client when it changes. */
static char status_text[128];
static unsigned status_seq = 1;
static unsigned status_told[DECKS];
static volatile int status_wanted[DECKS];   /* the client asked for it ("status 1"): older decks take no 'T' */
static volatile int status_ask;             /* a client has just asked: read the line now, not up to 300 ms later */

/* What apps send to the DIN MIDI output (see "The DIN MIDI port" below): a ring the sender empties, logs, and sends
 * to the clients that asked for it ("midi 1") as 'M' messages. One writer at a time (midi_busy). */
#define MIDI_RING 4096
static unsigned char midi_ring[MIDI_RING];
static volatile unsigned midi_w, midi_r;
static volatile int midi_busy;
static volatile int midi_wanted[DECKS];
/* The last value of each channel's control changes, so that a client that asks for the output later (or connects
 * after the app has sent its settings once, at its start) gets them all first. Kept from the bytes already sent (by
 * the sender, as it sends them), and from those written while there is no deck link (by the writer): bytes still in
 * the ring are not in them, so a client never gets one of those twice. With the parser's state, under midi_busy. */
static volatile int midi_replay[DECKS];    /* asked since its last control changes were sent: owed them */
static unsigned char midi_cc[16][128];     /* the value plus one, 0 for none yet */
static unsigned char midi_status, midi_need, midi_got, midi_first;

/*
 * The DIN MIDI port. On the unit the DIN sockets are an ALSA sound card of
 * their own (id "snddinmidi", name "snd-din-midi") with one raw MIDI device,
 * which apps find by going through the cards. Here the shim stands in for
 * that card's device files, card 31 (/dev/snd/controlC31 and midiC31D0), as
 * it does for the panel's: alsa-lib finds the card, opens it and its raw MIDI
 * device by any of their names ("hw:31,0", "hw:CARD=snddinmidi,DEV=0"), and
 * its handles are its own. Its requests are answered below: the card's
 * information, one raw MIDI device and nothing else (no PCM, no controls).
 * What an app writes to the device goes to the deck link (midi_write).
 * Under Linux 6.12 the card's id is "SerialMIDI0".
 * Its input reads nothing. The stock app does not look for it.
 */
#define MIDI_CARD 31
#define ENOTTY_ 25
#define ENXIO_ 6
#define ENOENT_ 2

static int midi_errno(int e)
{
    *__errno_location() = e;
    return -1;
}

static void midi_text(unsigned char *to, unsigned size, const char *text)
{
    unsigned n = strlen(text);

    memset(to, 0, size);
    memcpy(to, text, n < size ? n : size - 1);
}

/* struct snd_rawmidi_info of the kernel's sound/asound.h: 268 bytes */
static void midi_info(unsigned *info, int stream)
{
    unsigned char *bytes = (unsigned char *)info;

    info[0] = 0;                        /* device */
    info[1] = 0;                        /* subdevice */
    info[2] = stream;
    info[3] = MIDI_CARD;
    info[4] = 7;                        /* SNDRV_RAWMIDI_INFO_OUTPUT | INPUT | DUPLEX */
    midi_text(bytes + 20, 64, "snd-din-midi");
    midi_text(bytes + 84, 80, "snd-din-midi");
    midi_text(bytes + 164, 32, "");
    info[49] = 1;                       /* subdevices_count, at 196 */
    info[50] = 1;                       /* subdevices_avail */
}

/* The card's control, /dev/snd/controlC31: SNDRV_CTL_IOCTL_* ('U'). */
static int midi_ctl_ioctl(unsigned long req, void *arg)
{
    int *n = arg;

    switch (req & 0xFF) {
    case 0x00:                          /* PVERSION */
        *n = 0x00020000;
        return 0;
    case 0x01: {                        /* CARD_INFO: struct snd_ctl_card_info, 376 bytes */
        unsigned char *c = arg;

        memset(c, 0, 376);
        *(int *)c = MIDI_CARD;
        midi_text(c + 8, 16, k612() ? "SerialMIDI0" : "snddinmidi");
        midi_text(c + 24, 16, k612() ? "SerialMIDI" : "snd-din-midi");
        midi_text(c + 40, 32, k612() ? "SerialMIDI" : "snd-din-midi");
        midi_text(c + 72, 80, k612() ? "Serial MIDI" : "snd-din-midi");
        return 0;
    }
    case 0x10:                          /* ELEM_LIST: no controls */
        n[2] = 0;                       /* used */
        n[3] = 0;                       /* count */
        return 0;
    case 0x16:                          /* SUBSCRIBE_EVENTS */
    case 0x32:                          /* PCM_PREFER_SUBDEVICE */
    case 0x42:                          /* RAWMIDI_PREFER_SUBDEVICE */
    case 0xD0:                          /* POWER */
        return 0;
    case 0xD1:                          /* POWER_STATE */
        *n = 0;
        return 0;
    case 0x20:                          /* HWDEP_NEXT_DEVICE */
    case 0x30:                          /* PCM_NEXT_DEVICE */
        *n = -1;
        return 0;
    case 0x40:                          /* RAWMIDI_NEXT_DEVICE */
        *n = *n < 0 ? 0 : -1;
        return 0;
    case 0x41: {                        /* RAWMIDI_INFO: device, subdevice and stream asked for */
        unsigned *info = arg;

        if (info[0] != 0 || (info[1] != 0 && info[1] != (unsigned)-1)) {
            return midi_errno(ENXIO_);
        }
        midi_info(info, info[2]);
        return 0;
    }
    case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:     /* ELEM_INFO, READ, WRITE, LOCK, UNLOCK */
        return midi_errno(ENOENT_);
    case 0x21: case 0x31:               /* HWDEP_INFO, PCM_INFO */
        return midi_errno(ENXIO_);
    }
    return midi_errno(ENOTTY_);
}

/* The raw MIDI device, /dev/snd/midiC31D0: SNDRV_RAWMIDI_IOCTL_* ('W'). */
static int midi_dev_ioctl(int fd, unsigned long req, void *arg)
{
    int (*real_fcntl)(int, int, ...) = dlsym(RTLD_NEXT, "fcntl");

    switch (req & 0xFF) {
    case 0x00:                          /* PVERSION */
        *(int *)arg = 0x00020000;
        return 0;
    case 0x01:                          /* INFO: the output's, when the device was opened for it */
        midi_info(arg, (real_fcntl(fd, 3 /* F_GETFL */) & 3) != 0 ? 0 : 1);
        return 0;
    case 0x10:                          /* PARAMS */
    case 0x30:                          /* DROP */
    case 0x31:                          /* DRAIN: what was written is already taken */
        return 0;
    case 0x20: {                        /* STATUS: nothing waiting, no overruns */
        /* Read and write, the size of the 32-bit time or the 64-bit time structure: anything else is not ours. */
        unsigned size = (req >> 16) & 0x3FFF;

        if ((req >> 30) != 3 || (size != 36 && size != 48)) {
            return midi_errno(ENOTTY_);
        }
        memset((char *)arg + 4, 0, size - 4);
        return 0;
    }
    }
    return midi_errno(ENOTTY_);
}

/*
 * A write to the raw MIDI device: into the ring the deck link's sender
 * empties, whole or not at all for what fits, and never a byte dropped. A
 * full ring makes a non-blocking writer's write fail with EAGAIN, and a
 * blocking one wait. More than half the ring at once is taken in parts (a
 * short write, as a device's buffer would).
 */
static volatile int server_state;     /* the deck server's, see deck_server() */

/* Follows the bytes written (running status included) and keeps the control changes in midi_cc. Under midi_busy. */
static void midi_keep(const unsigned char *b, size_t n)
{
    size_t k;

    for (k = 0; k < n; k++) {
        if (b[k] >= 0xF8) {
            continue;                           /* real time: between any two bytes, changes nothing */
        }
        if (b[k] >= 0xF0) {
            midi_status = 0;                    /* system common or exclusive: no running status after it */
            continue;
        }
        if (b[k] >= 0x80) {
            midi_status = b[k];
            midi_need = (b[k] & 0xE0) == 0xC0 ? 1 : 2;  /* program change and channel pressure take one */
            midi_got = 0;
            continue;
        }
        if (!midi_status) {
            continue;                           /* data of a system message */
        }
        if (midi_got == 0) {
            midi_first = b[k];
        }
        if (++midi_got == midi_need) {
            if ((midi_status & 0xF0) == 0xB0) {
                midi_cc[midi_status & 15][midi_first] = b[k] + 1;
            }
            midi_got = 0;
        }
    }
}

/* The deck link's line "midiin <hex bytes>": what the apps that have the raw MIDI device open read from it. */
static void midi_in(const char *hex)
{
    unsigned char bytes[64];
    int n = 0, k = 0, fd;
    unsigned b;

    while (n < (int)sizeof(bytes) && sscanf(hex, " %2x%n", &b, &k) == 1) {
        bytes[n++] = b;
        hex += k;
    }
    for (fd = 0; n && fd < MAX_FD; fd++) {
        if (fake_name[fd] == FAKE_DEVS[SNDMIDI].path && fake_peer[fd] >= 0) {
            send(fake_peer[fd], bytes, n, MSG_DONTWAIT | MSG_NOSIGNAL);    /* full: nobody reads it */
        }
    }
}

static ssize_t midi_write(int fd, const void *buf, size_t n)
{
    int (*real_fcntl)(int, int, ...) = dlsym(RTLD_NEXT, "fcntl");
    int nonblock = (real_fcntl(fd, 3 /* F_GETFL */) & 04000) != 0;

    while (__sync_lock_test_and_set(&midi_busy, 1)) {
    }
    if (server_state != 2) {    /* no deck link (DJSDEV_PORT=0, or not yet up): kept for a client that comes later */
        midi_keep(buf, n);
        __sync_lock_release(&midi_busy);
        return n;
    }
    __sync_lock_release(&midi_busy);

    if (n > MIDI_RING / 2) {
        n = MIDI_RING / 2;
    }
    for (;;) {
        int took = 0;

        while (__sync_lock_test_and_set(&midi_busy, 1)) {
        }
        if (MIDI_RING - (midi_w - midi_r) >= n) {
            unsigned i;

            for (i = 0; i < n; i++) {
                midi_ring[(midi_w + i) % MIDI_RING] = ((const unsigned char *)buf)[i];
            }
            __sync_synchronize();
            midi_w += n;
            took = 1;
        }
        __sync_lock_release(&midi_busy);
        if (took) {
            return n;
        }
        if (nonblock) {
            return midi_errno(11 /* EAGAIN */);
        }
        usleep(2000);
    }
}

static void status_read(void)
{
    char text[sizeof(status_text)];
    size_t n = 0;
    void *f = fopen(STATUS_FILE, "re");

    if (f) {
        n = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
    }
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) {
        n--;
    }
    text[n] = 0;
    if (strcmp(text, status_text)) {
        memcpy(status_text, text, n + 1);
        status_seq++;
    }
}

static int deck_send(int fd, const void *buf, unsigned n)
{
    const char *p = buf;

    while (n) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);

        if (r <= 0) {
            return -1;
        }
        p += r;
        n -= r;
    }
    return 0;
}

/* One message to client i. A client that cannot be sent to is dropped (its
 * reader, woken by the shutdown, closes it). */
static void deck_msg(int i, const unsigned char *hdr, const void *body, unsigned n)
{
    int fd = deck_fd[i];

    if (fd >= 0 && (deck_send(fd, hdr, 8) || deck_send(fd, body, n))) {
        deck_fd[i] = -1;
        shutdown(fd, 2);
    }
}

/* Rows y0 to y1 of the sender's copy, w pixels wide. */
static void deck_screen(int i, int y0, int y1, int w)
{
    unsigned char hdr[8];
    int y;

    if (y1 <= y0 || !w) {
        return;
    }
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'S';
    hdr[2] = y0 & 0xFF;
    hdr[3] = y0 >> 8;
    hdr[4] = (y1 - y0) & 0xFF;
    hdr[5] = (y1 - y0) >> 8;
    hdr[6] = w & 0xFF;
    hdr[7] = w >> 8;
    deck_msg(i, hdr, sent + y0 * SHOT_W * 4, w * 4);
    for (y = y0 + 1; y < y1 && deck_fd[i] >= 0; y++) {
        if (deck_send(deck_fd[i], sent + y * SHOT_W * 4, w * 4)) {
            shutdown(deck_fd[i], 2);
            deck_fd[i] = -1;
        }
    }
}

/* What was written to the DIN MIDI output: logged (in lines of up to 32 bytes, real-time bytes such as the clock left out:
 * many a second) and sent to the clients that asked for it. The sender's, every 5 ms. */
static void midi_drain(void)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char hdr[8], bytes[MIDI_RING];
    char line[3 * 32 + 1];
    static unsigned char kept[16 * 128 * 3 + 2];   /* every control change, then the running status and a first byte */
    unsigned r, n, k, at = 0;
    int i, ch, cc;

    for (i = 0; i < DECKS; i++) {           /* the control changes kept, to a client that has just asked */
        if (!midi_replay[i] || !midi_wanted[i] || deck_fd[i] < 0 || deck_fresh[i]) {
            continue;
        }
        midi_replay[i] = 0;
        n = 0;
        while (__sync_lock_test_and_set(&midi_busy, 1)) {
        }
        for (ch = 0; ch < 16; ch++) {
            for (cc = 0; cc < 128; cc++) {
                if (midi_cc[ch][cc]) {
                    kept[n++] = 0xB0 | ch;
                    kept[n++] = cc;
                    kept[n++] = midi_cc[ch][cc] - 1;
                }
            }
        }
        if (midi_status) {                  /* the app's running status again, and a message's first byte */
            kept[n++] = midi_status;
            if (midi_got) {
                kept[n++] = midi_first;
            }
        } else if (n) {
            kept[n++] = 0xF7;               /* none, as inside a system message: its data bytes must not read as a change */
        }
        __sync_lock_release(&midi_busy);
        if (n) {
            memset(hdr, 0, sizeof(hdr));
            hdr[0] = 'M';
            hdr[2] = n & 0xFF;
            hdr[3] = n >> 8;
            deck_msg(i, hdr, kept, n);
        }
    }
    r = midi_r;
    n = midi_w - r;
    if (!n) {
        return;
    }
    __sync_synchronize();
    for (k = 0; k < n; k++) {
        bytes[k] = midi_ring[(r + k) % MIDI_RING];
    }
    midi_r = r + n;
    while (__sync_lock_test_and_set(&midi_busy, 1)) {
    }
    midi_keep(bytes, n);
    __sync_lock_release(&midi_busy);
    for (k = 0; k <= n; k++) {
        if (at && (k == n || at == sizeof(line) - 1)) {
            line[at] = 0;
            fprintf(stderr, "[djsdev] DIN MIDI out:%s\n", line);
            at = 0;
        }
        if (k < n && bytes[k] < 0xF8) {
            line[at++] = ' ';
            line[at++] = hex[bytes[k] >> 4];
            line[at++] = hex[bytes[k] & 15];
        }
    }
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'M';
    hdr[2] = n & 0xFF;
    hdr[3] = n >> 8;
    for (i = 0; i < DECKS; i++) {
        if (midi_wanted[i] && !midi_replay[i] && deck_fd[i] >= 0 && !deck_fresh[i]) {   /* its replay comes first */
            deck_msg(i, hdr, bytes, n);
        }
    }
}

static void *deck_sender(void *arg)
{
    static unsigned char last[SPI_FRAME];
    unsigned char hdr[8], tx[SPI_FRAME];
    int i, y0, y1, ch, any, changed, w, h, a, b;
    int fresh[DECKS];
    unsigned tick;

    (void)arg;
    for (tick = 0;; tick++) {
        usleep(5000);
        midi_drain();
        for (any = 0, i = 0; i < DECKS; i++) {
            any |= deck_fd[i] >= 0;
        }
        if (!any) {
            ring_r[0] = ring_w[0];
            ring_r[1] = ring_w[1];
            continue;
        }
        /* Sound every 5 ms, in runs that do not wrap. */
        for (ch = 0; ch < 2; ch++) {
            while (ring_r[ch] != ring_w[ch]) {
                unsigned r = ring_r[ch], at = r % RING_FRAMES, n = ring_w[ch] - r;

                if (n > RING_FRAMES) {          /* overrun: keep the newest */
                    ring_r[ch] = ring_w[ch] - RING_FRAMES / 2;
                    continue;
                }
                if (n > RING_FRAMES - at) {
                    n = RING_FRAMES - at;
                }
                if (n > 4096) {
                    n = 4096;
                }
                memset(hdr, 0, sizeof(hdr));
                hdr[0] = 'A';
                hdr[1] = ch;
                hdr[2] = n & 0xFF;
                hdr[3] = n >> 8;
                /* Where these frames are in the output (frames written to it
                 * since the start, low 32 bits): both outputs are written
                 * block for block, so equal positions are the same moment. */
                hdr[4] = r & 0xFF;
                hdr[5] = (r >> 8) & 0xFF;
                hdr[6] = (r >> 16) & 0xFF;
                hdr[7] = r >> 24;
                for (i = 0; i < DECKS; i++) {
                    if (!deck_fresh[i]) {
                        deck_msg(i, hdr, ring[ch] + at * 2, n * 8);
                    }
                }
                ring_r[ch] = r + n;
            }
        }
        for (any = 0, i = 0; i < DECKS; i++) {
            any |= deck_fresh[i];
        }
        if (tick % 3 && !any) {             /* screen and lamps every 15 ms */
            continue;
        }
        /* The rows to send are copied while nothing draws, so that an
         * update never holds parts of two frames. */
        for (any = 0, i = 0; i < DECKS; i++) {
            fresh[i] = deck_fresh[i];
            any |= fresh[i];
        }
        pthread_mutex_lock(&shot_lock);
        y0 = dirty_y0;
        y1 = dirty_y1;
        dirty_y0 = SHOT_H;
        dirty_y1 = 0;
        w = shot_w;
        h = shot_h;
        a = any ? 0 : y0;
        b = any ? h : y1;
        if (b > a) {
            memcpy(sent + a * SHOT_W * 4, shot + a * SHOT_W * 4, (b - a) * SHOT_W * 4);
        }
        pthread_mutex_unlock(&shot_lock);
        if (tick % 60 == 0 || status_ask) { /* the status line, every 300 ms and when a client asks */
            status_ask = 0;
            status_read();
        }
        changed = 0;
        if (panel_spi) {
            memcpy(tx, panel_spi->tx, SPI_FRAME);
            changed = memcmp(tx, last, SPI_FRAME) != 0;
            memcpy(last, tx, SPI_FRAME);
        }
        memset(hdr, 0, sizeof(hdr));
        hdr[0] = 'L';
        for (i = 0; i < DECKS; i++) {
            if (deck_fd[i] < 0 || (deck_fresh[i] && !fresh[i])) {
                continue;               /* connected since the copy: next time */
            }
            if (fresh[i]) {
                project_told[i] = 0;
                status_told[i] = 0;
            }
            if (status_wanted[i] && status_told[i] != status_seq) {
                unsigned char shdr[8];
                char copy[sizeof(status_text)];
                unsigned n, seq = status_seq;

                memcpy(copy, status_text, sizeof(copy));
                n = strlen(copy);
                memset(shdr, 0, sizeof(shdr));
                shdr[0] = 'T';
                shdr[2] = n;
                status_told[i] = seq;
                deck_msg(i, shdr, copy, n);
            }
            if (project_told[i] != project_seq) {
                unsigned char phdr[8];
                char copy[sizeof(project_path)];
                unsigned n, seq = project_seq;

                memcpy(copy, project_path, sizeof(copy));
                n = strlen(copy);
                memset(phdr, 0, sizeof(phdr));
                phdr[0] = 'P';
                phdr[2] = n & 0xFF;
                phdr[3] = n >> 8;
                project_told[i] = seq;
                if (n) {
                    deck_msg(i, phdr, copy, n);
                }
            }
            if (fresh[i]) {
                deck_fresh[i] = 0;
                deck_screen(i, 0, h, w);
                if (panel_spi) {
                    deck_msg(i, hdr, tx, SPI_FRAME);
                }
            } else {
                deck_screen(i, y0, y1, w);
                if (changed) {
                    deck_msg(i, hdr, tx, SPI_FRAME);
                }
            }
        }
    }
    return 0;
}

/* One client's commands, and the input's sound after an "in" line. */
static void *deck_reader(void *arg)
{
    int i = (int)(long)arg, fd = deck_fd[i], frames, k;
    int touching = 0, touch_kind;   /* this deck's finger is on the screen */
    char buf[2048], line[128];
    unsigned n = 0, raw = 0;            /* raw: bytes of input sound still to come */
    unsigned char half[4];

    for (;;) {
        ssize_t r = recv(fd, buf, sizeof(buf), 0);

        if (r <= 0) {
            break;
        }
        for (k = 0; k < r; k++) {
            if (raw) {
                half[(4 - raw % 4) % 4] = buf[k];
                if (--raw % 4 == 0) {
                    unsigned w = in_w;

                    in_ring[(w % RING_FRAMES) * 2] = (short)(half[0] | half[1] << 8);
                    in_ring[(w % RING_FRAMES) * 2 + 1] = (short)(half[2] | half[3] << 8);
                    in_w = w + 1;
                }
                continue;
            }
            if (n < sizeof(line) - 2) {
                line[n++] = buf[k];
            }
            if (buf[k] == '\n') {
                line[n] = 0;
                if (sscanf(line, "in %i", &frames) == 1 && frames > 0 && frames <= 65536) {
                    raw = frames * 4;
                } else if (sscanf(line, "status %i", &frames) == 1) {
                    status_told[i] = 0;
                    status_wanted[i] = frames != 0;
                    status_ask = 1;
                } else if (sscanf(line, "midi %i", &frames) == 1) {
                    midi_replay[i] = frames != 0;
                    midi_wanted[i] = frames != 0;
                } else if (!strncmp(line, "midiin ", 7)) {
                    midi_in(line + 7);
                } else if (sscanf(line, "pace %i", &frames) == 1) {
                    pace_ppm = frames < -200000 ? -200000 : frames > 200000 ? 200000 : frames;
                } else {
                    if (sscanf(line, "touch %i", &touch_kind) == 1) {
                        touching = touch_kind != 0;
                    }
                    panel_command(line);
                }
                n = 0;
            }
        }
    }
    if (deck_fd[i] == fd) {
        deck_fd[i] = -1;
    }
    if (touching) {          /* this deck's finger on the screen when it went is lifted */
        panel_command("touch 0 0 0");
    }
    pace_ppm = 0;            /* the guest's clock again, until a deck says otherwise */
    usleep(100000);          /* let the sender finish with it */
    close(fd);
    fprintf(stderr, "[djsdev] deck link: closed\n");
    return 0;
}

/* The deck server: 0 not running, 1 starting, 2 listening. A server that
 * gave up is 0 again, and deck_start() can start another. */
static volatile int server_state;

static void *deck_server(void *arg)
{
    static volatile int sender_up;
    const char *e = getenv("DJSDEV_PORT");
    int port = e && *e ? atoi(e) : 7310, one = 1, ls, fd, i, tries;
    unsigned char addr[16];
    pthread_t t;

    (void)arg;
    if (port <= 0) {
        server_state = 0;
        return 0;
    }
    memset(addr, 0, sizeof(addr));
    addr[0] = AF_INET;
    addr[2] = port >> 8;
    addr[3] = port & 0xFF;
    addr[4] = 127;
    addr[7] = 1;
    /* The program before this one (a boot menu that started it) may still
     * hold the port for a moment: try again for 30 s. Close on exec, so
     * that a program this one starts does not hold it in turn. */
    for (tries = 0;; tries++) {
        ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (ls >= 0) {
            setsockopt(ls, 1 /* SOL_SOCKET */, 2 /* SO_REUSEADDR */, &one, sizeof(one));
            if (bind(ls, addr, sizeof(addr)) == 0 && listen(ls, DECKS) == 0) {
                break;
            }
            close(ls);
        }
        if (tries == 120) {
            fprintf(stderr, "[djsdev] deck link: cannot listen on 127.0.0.1:%d\n", port);
            server_state = 0;
            return 0;
        }
        usleep(250000);
    }
    fprintf(stderr, "[djsdev] deck link on 127.0.0.1:%d\n", port);
    server_state = 2;
    if (!sender_up) {
        sender_up = !pthread_create(&t, 0, deck_sender, 0);
    }
    for (;;) {
        fd = accept4(ls, 0, 0, SOCK_CLOEXEC);
        if (fd < 0) {
            usleep(100000);
            continue;
        }
        for (i = 0; i < DECKS && deck_fd[i] >= 0; i++) {
        }
        if (i == DECKS) {
            close(fd);
            continue;
        }
        long send_timeout[2] = {0, 250000}; /* ARM Linux timeval */
        setsockopt(fd, 1 /* SOL_SOCKET */, 21 /* SO_SNDTIMEO */, send_timeout, sizeof(send_timeout));
        setsockopt(fd, 6 /* IPPROTO_TCP */, 1 /* TCP_NODELAY */, &one, sizeof(one));
        fprintf(stderr, "[djsdev] deck link: connected\n");
        status_wanted[i] = 0;
        midi_replay[i] = 0;
        midi_wanted[i] = 0;
        deck_fresh[i] = 1;
        deck_fd[i] = fd;
        pthread_create(&t, 0, deck_reader, (void *)(long)i);
    }
    return 0;
}

/* Keys in the app's own window become panel input. The event still goes to
 * the app. X keycodes as WSLg sends them (evdev code + 8):
 *   Enter / keypad Enter   main encoder push (held while the key is down)
 *   , and .                main encoder one step back / forward
 *   F1-F6                  encoders 1-6 one step forward, with Shift back
 *   Escape / Backspace     BACK (byte 1 bit 2)
 *   H                      HOME (byte 1 bit 3)
 *   Space, B, N            PLAY/PAUSE, STOP, REC (byte 2 bits 3, 2, 1)
 *   1-8, Q-I               step keys 1-8 (byte 3 bits 0-7), 9-16 (byte 4)
 * DJS-1000 shortcuts:
 *   P                      PROJECT (byte 5 bit 5): opens and closes its menu
 *   L, X, -, S             LIVE SAMPLING, FX, TEMPO RANGE, SYNC
 *                          (byte 5 bits 6-7, byte 6 bits 4-5)
 * On SP-16, M, C and G select MODE, SCENE and PATTERN.
 * DJS-1000 controls were found with tools/probe.py. Byte 5 bit 4 (button id 0) is tied to
 * power/standby: a press and release puts the app in standby ("transition
 * Standby!", tx byte 0x6C bit 1). No key is bound to it.
 * (JUCE itself takes the arrows and Page Up/Down for its lists.)
 */
int XNextEvent(void *display, void *event)
{
    static int (*real)(void *, void *);
    const int *e = event;
    int r, type, code, shift;

    if (!real) {
        real = dlsym(RTLD_NEXT, "XNextEvent");
    }
    for (;;) {
        r = real(display, event);
        type = e[0];
        /* Closing the app's window would make it quit, and it does not get
         * as far as exiting: it is left half shut down, its screen frozen.
         * The unit has no window to close, so the request is dropped. */
        if (type == 33 /* ClientMessage */ && e[6] == 32 &&
            (unsigned long)e[7] == XInternAtom(display, "WM_DELETE_WINDOW", 1)) {
            fprintf(stderr, "[djsdev] window close ignored: stop the emulator instead\n");
            continue;
        }
        break;
    }
    if (type != 2 /* KeyPress */ && type != 3 /* KeyRelease */) {
        return r;
    }
    shift = e[12] & 1;   /* XKeyEvent.state */
    code = e[13];        /* XKeyEvent.keycode */
    if (type == 2) {
        fprintf(stderr, "[djsdev] key %d (state 0x%x)\n", code, e[12]);
    }
    if (code == 36 || code == 104) {
        panel_bit(1, 1, type == 2);
    } else if (type == 2 && (code == 59 || code == 60)) {
        panel_enc(0, code == 60 ? 1 : -1);
    } else if (code == 9 || code == 22) {   /* Escape, Backspace: BACK */
        panel_bit(1, 2, type == 2);
    } else if (code == 43) {                /* H: HOME */
        panel_bit(1, 3, type == 2);
    } else if (code == 65) {                /* Space: PLAY/PAUSE */
        panel_bit(2, 3, type == 2);
    } else if (code == 56) {                /* B: STOP */
        panel_bit(2, 2, type == 2);
    } else if (code == 57) {                /* N: REC */
        panel_bit(2, 1, type == 2);
    } else if (code >= 10 && code <= 17) {  /* 1-8: step keys 1-8 */
        panel_bit(3, code - 10, type == 2);
    } else if (code >= 24 && code <= 31) {  /* Q-I: step keys 9-16 */
        panel_bit(4, code - 24, type == 2);
    } else if (DJSDEV_SP16 && code == 58) { /* M: MODE */
        panel_bit(2, 5, type == 2);
    } else if (DJSDEV_SP16 && code == 54) { /* C: SCENE */
        panel_bit(2, 6, type == 2);
    } else if (DJSDEV_SP16 && code == 42) { /* G: PATTERN */
        panel_bit(2, 7, type == 2);
    } else if (!DJSDEV_SP16 && code == 33) { /* P: PROJECT */
        panel_bit(5, 5, type == 2);
    } else if (!DJSDEV_SP16 && code == 46) { /* L: LIVE SAMPLING */
        panel_bit(5, 6, type == 2);
    } else if (!DJSDEV_SP16 && code == 53) { /* X: FX */
        panel_bit(5, 7, type == 2);
    } else if (!DJSDEV_SP16 && code == 20) { /* -: TEMPO RANGE */
        panel_bit(6, 4, type == 2);
    } else if (!DJSDEV_SP16 && code == 39) { /* S: SYNC / MASTER (shows "No LINKED Players") */
        panel_bit(6, 5, type == 2);
    } else if (type == 2 && code >= 67 && code <= 72) {
        panel_enc(code - 66, shift ? -1 : 1);
    }
    return r;
}

/* The touch strip, which is what the second link (/dev/cdc_spi2.0) carries:
 * a 4-byte reply whose first byte is 127 less the position and whose second
 * has bit 7 set while the strip is touched (CdcManager's read). */
static int strip_last = DJSDEV_SP16 ? 64 : 0;

/* The reply to an exchange: the panel's input state for the panel link, the
 * strip's for the other. */
static void spi_reply(Spi *s)
{
    unsigned char f[SPI_FRAME];
    unsigned short c;
    int at = strip_at;

    /* Built aside and copied in one go: the app may read() meanwhile. */
    memset(f, 0, SPI_FRAME);
    if (s->rx_bytes != SPI_FRAME) {
        if (at >= 0) {
            strip_last = at & 0x7F;
        }
        f[0] = 0x7F - strip_last;
        f[1] = at >= 0 ? 0x80 : 0;
        memcpy(s->rx, f, SPI_FRAME);
        return;
    }
    panel_lock();
    memcpy(f, (const void *)panel, 0x7C);
    panel_unlock();
    f[0] = 0x01;
    c = crc_x25(f, 0x7C);
    f[0x7C] = c & 0xFF;
    f[0x7D] = c >> 8;
    memcpy(s->rx, f, SPI_FRAME);
}

/* The driver's timer: an exchange every interval ms, then wake the reader. */
static void *spi_thread(void *arg)
{
    Spi *s = arg;
    char one = 1;

    for (;;) {
        usleep((s->interval ? s->interval : 10) * 1000);
        if (!s->on) {
            continue;
        }
        /* Power/standby key (byte 5 bit 4), only with DJSDEV_POWER_PULSE=1:
         * held from the start and released five seconds after the app first
         * draws, which puts the app in standby (it then keeps asking the
         * panel for it, tx byte 0x6C bit 1, nothing answers that here). This
         * was the way to wake the panel while the audio device failed to
         * open. It is kept for looking at standby itself. */
        if (!DJSDEV_SP16 && s->rx_bytes == SPI_FRAME && power_ms >= 0 && getenv("DJSDEV_POWER_PULSE")) {
            if (!x_dpy) {
                panel_bit(5, 4, 1);
            } else if ((power_ms += s->interval ? s->interval : 10) >= 5000) {
                panel_bit(5, 4, 0);
                power_ms = -1;
                fprintf(stderr, "[djsdev] panel: power line released\n");
            }
        }
        spi_reply(s);
        if (s->frames++ < 3) {
            fprintf(stderr, "[djsdev] %s: reply #%lu\n", s->name, s->frames);
            dump("  rx", s->rx, s->rx_bytes ? s->rx_bytes : SPI_FRAME);
        }
        send(s->peer, &one, 1, MSG_DONTWAIT);
    }
    return 0;
}

/* A frame from the app: kept for the deck link (the lamps), logged when it changes. */
static void spi_sent(Spi *s, const unsigned char *buf, unsigned bytes, const char *how)
{
    if (bytes > SPI_FRAME) {
        bytes = SPI_FRAME;
    }
    memcpy(s->tx, buf, bytes);
    if (memcmp(s->tx, s->last_logged, SPI_FRAME)) {
        memcpy(s->last_logged, s->tx, SPI_FRAME);
        fprintf(stderr, "[djsdev] %s: new tx #%lu (%s, %u bytes)\n", s->name, ++s->tx_changes, how, bytes);
        dump("  tx", s->tx, bytes);
    }
}

/* The command pipe and the deck link: by the panel's timer or
 * its first exchange on spidev, or by a map of the frame buffer. Each starts once. One that could not start, or a server
 * that gave up, is tried again the next time. */
static void deck_start(void)
{
    static volatile int panel_up;
    static pthread_mutex_t lock;
    pthread_t t;

    pthread_mutex_lock(&lock);
    if (!panel_up) {
        panel_up = !pthread_create(&t, 0, panel_thread, 0);
    }
    if (!server_state) {
        server_state = 1;
        if (pthread_create(&t, 0, deck_server, 0)) {
            server_state = 0;
        }
    }
    pthread_mutex_unlock(&lock);
}

/*
 * The frame buffer, /dev/fb0: 800x480, RGB565, one page. The stock app and
 * the boot menu draw through X, but an app of one's own may draw here, as it
 * can on the unit. Each open gets a descriptor on a file in the guest's /tmp,
 * which the app maps as it would the frame buffer. The first time something
 * maps it, the shim maps it too. From then on it copies the rows that changed
 * into the screen copy above, which the deck link sends as it sends what
 * XPutImage draws.
 *
 * The copy is made when the app waits for the vertical blank or pans: the
 * frame it drew before is then whole. An app may draw just after the wait,
 * so when no other wait follows within 20 ms, that last frame is copied too.
 * Without either, the copy is made about every 50 ms. The wait returns at
 * once, but no more than 60 times a second, which paces an app that relies
 * on it. The GPU's driver is not given the stand-in (fb_gpu()).
 */
#define FB_W 800
#define FB_H 480
#define FB_BYTES (FB_W * FB_H * 2)
#define EINVAL 22

static void *(*real_mmap)(void *, size_t, int, int, int, long);
static const unsigned short *volatile fb_view;  /* the shim's own map */
static unsigned short fb_last[FB_W * FB_H];    /* what was copied last */
static unsigned char fb_row[FB_H];             /* rows changed in this scan */
static int fb_whole = 1;                       /* copy every row next time */
static volatile int fb_busy, fb_pending;
static volatile long long fb_scanned_us, fb_vsync_us, fb_kick_us;

/* Whether a library's file name is one of Vivante's: libGAL, libEGL or
 * libGLESv2, maybe with a flavour (-fb, -x11 and so on), then .so and maybe
 * a version (.2.0.0). */
static int fb_gpu_name(const char *name)
{
    static const char *const stem[] = { "libGAL", "libEGL", "libGLESv2" };
    const char *p = 0;
    unsigned i;

    for (i = 0; i < 3 && !p; i++) {
        if (!strncmp(name, stem[i], strlen(stem[i]))) {
            p = name + strlen(stem[i]);
        }
    }
    if (!p) {
        return 0;
    }
    if (*p == '-') {
        for (p++; (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'); p++) {
        }
    }
    if (strncmp(p, ".so", 3)) {
        return 0;
    }
    for (p += 3; *p == '.' || (*p >= '0' && *p <= '9'); p++) {
    }
    return !*p;
}

/* Whether an open() comes from the GPU's driver, which is not given the stand-in: without its kernel driver it
 * would crash past it, where it otherwise fails at once and the app falls
 * back to drawing itself. */
static int fb_gpu(const void *caller)
{
    const char *info[4] = { 0 };         /* Dl_info: dli_fname first */
    const char *name;

    if (!dladdr(caller, info) || !info[0]) {
        return 0;
    }
    name = strrchr(info[0], '/');
    return fb_gpu_name(name ? name + 1 : info[0]);
}

static int is_fb(int fd)
{
    const char *dev = fake_fd(fd);

    return dev && !strcmp(dev, "/dev/fb0");
}

static void fb_scan(void)
{
    int x, y, y0 = FB_H, y1 = 0, drew = 0;

    if (!fb_view || __sync_lock_test_and_set(&fb_busy, 1)) {
        return;
    }
    for (y = 0; y < FB_H; y++) {
        unsigned short *l = fb_last + y * FB_W;
        int differs = memcmp(l, fb_view + y * FB_W, FB_W * 2) != 0;

        drew |= differs;
        fb_row[y] = fb_whole || differs;
        if (fb_row[y]) {
            memcpy(l, fb_view + y * FB_W, FB_W * 2);
            if (y < y0) {
                y0 = y;
            }
            y1 = y + 1;
        }
    }
    fb_whole = 0;
    fb_scanned_us = now_us();
    if (drew) {
        status_drawn();
    }
    if (y1) {
        /* Into the screen copy while the sender does not read it, at (1, 1) as the stock app's window: the deck
         * crops that corner off, and a touch is placed for it. */
        pthread_mutex_lock(&shot_lock);
        for (y = y0; y < y1; y++) {
            const unsigned short *l = fb_last + y * FB_W;
            unsigned char *o = shot + ((y + 1) * SHOT_W + 1) * 4;

            if (!fb_row[y]) {
                continue;
            }
            for (x = 0; x < FB_W; x++, o += 4) {
                unsigned p = l[x];

                o[0] = (p << 3 | (p >> 2 & 7)) & 0xFF;      /* B */
                o[1] = (p >> 3 & 0xFC) | (p >> 9 & 3);      /* G */
                o[2] = (p >> 8 & 0xF8) | p >> 13;           /* R */
                o[3] = 0xFF;
            }
        }
        shot_w = FB_W + 1;
        shot_h = FB_H + 1;
        if (y0 + 1 < dirty_y0) {
            dirty_y0 = y0 + 1;
        }
        if (y1 + 1 > dirty_y1) {
            dirty_y1 = y1 + 1;
        }
        pthread_mutex_unlock(&shot_lock);
    }
    __sync_lock_release(&fb_busy);
}

/* After a wait for the vertical blank or a pan: the frame drawn after it
 * is copied once no other follows for 20 ms (fb_thread). */
static void fb_kick(long long now)
{
    fb_kick_us = now;
    __sync_synchronize();
    fb_pending = 1;
}

static void *fb_thread(void *arg)
{
    long long now;

    (void)arg;
    for (;;) {
        usleep(5000);
        now = now_us();
        if (fb_pending && now - fb_kick_us >= 20000) {
            /* Cleared only if no kick came since it was read. */
            if (__sync_bool_compare_and_swap(&fb_pending, 1, 0) && now - fb_kick_us >= 20000) {
                fb_scan();
            } else {
                fb_pending = 1;
            }
        } else if (!fb_pending && now - fb_scanned_us >= 50000) {
            fb_scan();
        }
    }
    return 0;
}

/* The first map of the frame buffer, by whoever. */
static void fb_start(int fd)
{
    static volatile int lock;
    void *view;
    pthread_t t;

    if (fb_view) {
        deck_start();           /* a server that gave up, again */
        return;
    }
    while (__sync_lock_test_and_set(&lock, 1)) {
    }
    if (!fb_view) {
        view = real_mmap(0, FB_BYTES, 1 /* PROT_READ */, 1 /* MAP_SHARED */, fd, 0);
        if (view == (void *)-1) {
            fprintf(stderr, "[djsdev] /dev/fb0: the shim cannot map it, the deck will not show it\n");
        } else if (pthread_create(&t, 0, fb_thread, 0)) {
            munmap(view, FB_BYTES);
            fprintf(stderr, "[djsdev] /dev/fb0: no thread to copy it, the deck will not show it\n");
        } else {
            fb_view = view;
            fprintf(stderr, "[djsdev] /dev/fb0: mapped, the deck shows it\n");
            deck_start();
        }
    }
    __sync_lock_release(&lock);
}

/* A map of the frame buffer must lie within it. */
static int fb_range(long long off, size_t len)
{
    if (off < 0 || len > FB_BYTES || off > (long long)(FB_BYTES - len)) {
        *__errno_location() = EINVAL;
        return 0;
    }
    return 1;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    void *p;

    if (!real_mmap) {
        real_mmap = dlsym(RTLD_NEXT, "mmap");
    }
    if (is_fb(fd) && !fb_range(off, len)) {
        return (void *)-1;
    }
    p = real_mmap(addr, len, prot, flags, fd, off);
    if (p != (void *)-1 && is_fb(fd)) {
        fb_start(fd);
    }
    return p;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, long long off)
{
    static void *(*real)(void *, size_t, int, int, int, long long);
    void *p;

    if (!real) {
        real = dlsym(RTLD_NEXT, "mmap64");
    }
    if (!real_mmap) {
        real_mmap = dlsym(RTLD_NEXT, "mmap");
    }
    if (is_fb(fd) && !fb_range(off, len)) {
        return (void *)-1;
    }
    p = real(addr, len, prot, flags, fd, off);
    if (p != (void *)-1 && is_fb(fd)) {
        fb_start(fd);
    }
    return p;
}

/* The mode: fb_var_screeninfo, 40 words. */
static void fb_mode(unsigned *v)
{
    memset(v, 0, 160);
    v[0] = v[2] = FB_W;         /* xres, xres_virtual */
    v[1] = v[3] = FB_H;         /* yres, yres_virtual: one page */
    v[6] = 16;                  /* bits_per_pixel */
    v[8] = 11;                  /* red: offset, length */
    v[9] = 5;
    v[11] = 5;                  /* green */
    v[12] = 6;
    v[15] = 5;                  /* blue at 0 */
}

static int fb_ioctl(unsigned long req, void *arg)
{
    unsigned *u = arg;

    switch (req) {
    case 0x4600:                /* FBIOGET_VSCREENINFO */
    case 0x4601:                /* FBIOPUT_VSCREENINFO: the mode stays, as the driver answers */
        if (u) {
            fb_mode(u);
        }
        return 0;
    case 0x4602:                /* FBIOGET_FSCREENINFO: fb_fix_screeninfo, 68 bytes */
        if (u) {
            memset(u, 0, 68);
            memcpy(u, "djsdev fb", 10);
            u[5] = FB_BYTES;    /* smem_len */
            u[8] = 2;           /* visual: FB_VISUAL_TRUECOLOR */
            u[11] = FB_W * 2;   /* line_length */
        }
        return 0;
    case 0x4606:                /* FBIOPAN_DISPLAY: there is one page */
        if (u && (u[4] || u[5])) {      /* xoffset, yoffset */
            break;
        }
        fb_scan();
        fb_kick(now_us());
        return 0;
    case 0x40044620: {          /* FBIO_WAITFORVSYNC: the frame before it is whole */
        long long now, wait;

        fb_scan();
        now = now_us();
        wait = fb_vsync_us + 16667 - now;
        if (wait > 0 && wait <= 16667) {
            usleep((unsigned)wait);
            now += wait;
        }
        fb_vsync_us = now;
        fb_kick(now_us());
        return 0;
    }
    case 0x4611:                /* FBIOBLANK */
        return 0;
    default:
        fprintf(stderr, "[djsdev] ioctl(/dev/fb0, 0x%lx) not emulated\n", req);
    }
    *__errno_location() = EINVAL;
    return -1;
}

/* The tempo slider at its centre: its reading (0x58) and the centre's
 * reference (0x56). */
static void slider_centre(void)
{
    if (DJSDEV_SP16) {
        panel_word(0x26, 1023);
        panel_word(0x28, 784);
        panel_word(0x2A, 1023);
    } else {
        panel_word(0x56, 512);
        panel_word(0x58, 512);
    }
}

#include "linux612.h"

static int open_common(const char *sym, const char *path, int flags, int mode, const void *caller)
{
    int (*real)(const char *, int, ...) = dlsym(RTLD_NEXT, sym);
    char other[256];
    int i = fake_match(path);
    int sv[2];

    if (i < 0) {
        path = path612(path, other, sizeof(other));

        size_t n = path ? strlen(path) : 0;

        if (n > 4 && n < sizeof(project_path) && !strcmp(path + n - 4, ".prj") && (flags & 3) == 0) {         /* O_RDONLY */
            memcpy(project_path, path, n + 1);
            project_seq++;
        }
        return real(path, flags, mode);
    }
    /* Writing only to a message queue: the queue's file (see queue_take()). */
    if (FAKE_DEVS[i].kind == DEV_MSG && (flags & 3) == O_WRONLY && queue_of(FAKE_DEVS[i].path) >= 0) {
        int fd = real(QUEUE_FILE[queue_of(FAKE_DEVS[i].path)], O_WRONLY | O_APPEND | O_CREAT, 0644);

        if (!real_write) {
            real_write = dlsym(RTLD_NEXT, "write");
        }
        if (fd >= 0) {
            real_write(fd, "\n", 1);
        }
        return fd;
    }
    if (FAKE_DEVS[i].kind == DEV_FB && fb_gpu(caller)) {
        *__errno_location() = 2;        /* ENOENT, as without a frame buffer */
        return -1;
    }
    if (FAKE_DEVS[i].kind == DEV_FB) {
        sv[0] = real(FB_FILE, 2 /* O_RDWR */ | O_CREAT | (flags & O_CLOEXEC), 0600);
        sv[1] = -1;
        if (sv[0] >= 0 && ftruncate(sv[0], FB_BYTES) < 0) {
            int e = *__errno_location();

            close(sv[0]);
            *__errno_location() = e;
            return -1;
        }
    } else if (FAKE_DEVS[i].kind == DEV_ZERO || FAKE_DEVS[i].kind == DEV_SPIDEV || FAKE_DEVS[i].kind == DEV_GPIO) {
        sv[0] = real("/dev/zero", 2 /* O_RDWR */ | (flags & O_CLOEXEC));
        sv[1] = -1;
    } else if (socketpair(AF_UNIX, FAKE_DEVS[i].kind == DEV_MSG ? SOCK_DGRAM : SOCK_STREAM, 0, sv) < 0) {
        fprintf(stderr, "[djsdev] %s(%s): socketpair failed\n", sym, path);
        return -1;
    }
    if (sv[0] >= 0 && sv[0] < MAX_FD) {
        fake_name[sv[0]] = FAKE_DEVS[i].path;
        fake_peer[sv[0]] = sv[1];
        fake_spi[sv[0]] = FAKE_DEVS[i].kind == DEV_SPIDEV ? spidev_open(path) : 0;
        if (FAKE_DEVS[i].kind == DEV_SPI && nspis < 4) {
            Spi *s = &spis[nspis++];

            memset(s, 0, sizeof(*s));
            s->name = FAKE_DEVS[i].path;
            s->fd = sv[0];
            s->peer = sv[1];
            s->rx_bytes = SPI_FRAME;
            s->interval = panel_profile.interval_ms;
            fake_spi[sv[0]] = s;
            if (strstr(s->name, "subucom_spi0.1")) {
                panel_spi = s;
                slider_centre();
            }
        }
    }
    fprintf(stderr, "[djsdev] %s(%s, 0x%x) = %d\n", sym, path, flags, sv[0]);
    if (sv[0] >= 0 && sv[1] >= 0) {
        dev_note(sv[0], FAKE_DEVS[i].path, 1);
    }
    if (sv[0] >= 0 && (FAKE_DEVS[i].kind == DEV_SNDCTL || FAKE_DEVS[i].kind == DEV_SNDMIDI)) {
        int (*real_fcntl)(int, int, ...) = dlsym(RTLD_NEXT, "fcntl");

        if (flags & 04000) {    /* O_NONBLOCK, as alsa-lib opens a device */
            real_fcntl(sv[0], 4 /* F_SETFL */, 04000);
        }
    }
    /* A reader of a message queue (the app, udev's shell only writes). */
    if (FAKE_DEVS[i].kind == DEV_MSG && (flags & 3) != 1 && sv[0] >= 0 && sv[0] < MAX_FD) {
        int q = queue_of(FAKE_DEVS[i].path);

        if (q >= 0) {
            pthread_t t;

            queue_fd[q] = sv[0];
            if (!queue_started[q]++) {
                pthread_create(&t, 0, queue_thread, (void *)(long)q);
            }
        }
    }
    return sv[0];
}

int open(const char *path, int flags, ...)
{
    int mode = 0;
    va_list ap;

    if (flags & O_CREAT) {
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return open_common("open", path, flags, mode, __builtin_return_address(0));
}

int open64(const char *path, int flags, ...)
{
    int mode = 0;
    va_list ap;

    if (flags & O_CREAT) {
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return open_common("open64", path, flags, mode, __builtin_return_address(0));
}

/*
 * The other names glibc gives these calls. A program built with fortified
 * headers, a 64-bit time_t or large files calls them in place of the plain
 * ones, and they do not come back through those. The stock app uses none.
 */
#define O_TMPFILE_ 020000000

static int openat_common(const char *sym, int dir, const char *path, int flags, int mode, const void *caller)
{
    int (*real)(int, const char *, int, ...);
    char other[256];

    if (fake_match(path) >= 0 || path612(path, other, sizeof(other)) != path) {
        return open_common("open64", path, flags, mode, caller);
    }
    real = dlsym(RTLD_NEXT, sym);
    return real(dir, path, flags, mode);
}

#define OPENAT(name)                                                                    \
    int name(int dir, const char *path, int flags, ...)                                 \
    {                                                                                   \
        int mode = 0;                                                                   \
        va_list ap;                                                                     \
                                                                                        \
        if (flags & (O_CREAT | O_TMPFILE_)) {                                           \
            va_start(ap, flags);                                                        \
            mode = va_arg(ap, int);                                                     \
            va_end(ap);                                                                 \
        }                                                                               \
        return openat_common(#name, dir, path, flags, mode, __builtin_return_address(0)); \
    }
OPENAT(openat)
OPENAT(openat64)

int __open_2(const char *path, int flags)
{
    return open_common("open", path, flags, 0, __builtin_return_address(0));
}

int __open64_2(const char *path, int flags)
{
    return open_common("open64", path, flags, 0, __builtin_return_address(0));
}

int __openat_2(int dir, const char *path, int flags)
{
    return openat_common("openat", dir, path, flags, 0, __builtin_return_address(0));
}

int __openat64_2(int dir, const char *path, int flags)
{
    return openat_common("openat64", dir, path, flags, 0, __builtin_return_address(0));
}

/* Questions about a path, answered for its stand-in (path612). */
#define ASK(name, type)                                                                 \
    int name(const char *path, type arg)                                                \
    {                                                                                   \
        static int (*real)(const char *, type);                                         \
        char other[256];                                                                \
                                                                                        \
        if (!real) {                                                                    \
            real = dlsym(RTLD_NEXT, #name);                                             \
        }                                                                               \
        return real(path612(path, other, sizeof(other)), arg);                          \
    }
ASK(access, int)
ASK(stat, void *)
ASK(stat64, void *)
ASK(__stat64_time64, void *)

/* The same for a file read through stdio: its own open does not come by the one above. */
#define FOPEN(name)                                                                     \
    void *name(const char *path, const char *mode)                                      \
    {                                                                                   \
        static void *(*real)(const char *, const char *);                               \
        char other[256];                                                                \
                                                                                        \
        if (!real) {                                                                    \
            real = dlsym(RTLD_NEXT, #name);                                             \
        }                                                                               \
        return real(path612(path, other, sizeof(other)), mode);                         \
    }
FOPEN(fopen)
FOPEN(fopen64)

/* One SUBUCOM_IOC_* call on an emulated SPI link. */
static int spi_ioctl(Spi *s, unsigned long req, void *arg)
{
    unsigned nr = req & 0xFF, dir = (req >> 30) & 3;   /* 2 = _IOR, 1 = _IOW */

    switch (nr) {
    case NR_MESSAGE: {
        /* struct subucom_ioc_transfer { u8 multi_id, _reserved, part_id,
         * part_num. u32 bytes. u64 tx_buf. } -- only the first one is kept. */
        const unsigned char *t = arg;
        unsigned bytes = *(const unsigned *)(t + 4);
        const unsigned char *buf = (const unsigned char *)*(const unsigned *)(t + 8);

        spi_sent(s, buf, bytes, t[0] ? "multi" : "message");
        return 0;
    }
    case NR_TIMER_STATUS:
        if (dir == 2) {
            *(unsigned char *)arg = s->on;
        } else {
            s->on = *(unsigned char *)arg;
            fprintf(stderr, "[djsdev] %s: timer %s (interval %u ms, rx %u bytes)\n",
                    s->name, s->on ? "on" : "off", s->interval, s->rx_bytes);
            if (s->on && !s->thread) {
                pthread_t t;

                s->thread = 1;
                pthread_create(&t, 0, spi_thread, s);
                deck_start();
            }
        }
        return 0;
    case NR_TIMER_INTERVAL:
        if (dir == 2) {
            *(unsigned *)arg = s->interval;
        } else {
            s->interval = *(unsigned *)arg;
        }
        return 0;
    case NR_BITS_PER_WORD:
        if (dir == 2) {
            *(unsigned short *)arg = s->bits_per_word ? s->bits_per_word : 8;
        } else {
            s->bits_per_word = *(unsigned short *)arg;
        }
        return 0;
    case NR_RX_BYTES:
        if (dir == 2) {
            *(unsigned *)arg = s->rx_bytes;
        } else {
            s->rx_bytes = *(unsigned *)arg;
            if (s->rx_bytes > SPI_FRAME) {
                s->rx_bytes = SPI_FRAME;
            s->interval = panel_profile.interval_ms;
            }
        }
        return 0;
    case NR_GPIO_LEVEL:
        *(unsigned char *)arg = 1;
        return 0;
    case NR_GPIO_NUM:
        s->gpio_num = *(unsigned *)arg;
        return 0;
    case NR_RD_ENDIAN:
        *(unsigned char *)arg = s->endian;
        return 0;
    case NR_WR_ENDIAN:
        s->endian = *(unsigned char *)arg;
        return 0;
    }
    fprintf(stderr, "[djsdev] %s: ioctl 0x%lx not emulated\n", s->name, req);
    return 0;
}

int ioctl(int fd, unsigned long req, ...)
{
    int (*real)(int, unsigned long, void *) = dlsym(RTLD_NEXT, "ioctl");
    const char *dev = fake_fd(fd);
    void *arg;
    va_list ap;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    /* WirelessLanMonitor::checkEtherLanConnection asks the Ethernet
     * driver, on "eth0", with the device-private requests 0x89fc, 0x89fd and
     * 0x89fe (the last answers through the ifreq's data pointer: non-zero
     * when the cable is in, NetworkManager sets up with 0x89ff). The host kernel cannot take those (the app
     * sees ENOTTY and thinks there is no cable, and the Pro DJ Link stack
     * stays down): the cable is in. */
    if (!dev && (req == 0x89fc || req == 0x89fd || req == 0x89fe || req == 0x89ff) && arg &&
        !strncmp((const char *)arg, "eth0", 5)) {
        int *state = *(int **)((char *)arg + 16);

        if (req == 0x89fe && state) {
            *state = 1;
        }
        return 0;
    }
    /* The SP-16 asks ethtool for the Ethernet carrier instead of using
     * the DJS-1000's switch-driver requests. */
    if (DJSDEV_SP16 && !dev && req == 0x8946 /* SIOCETHTOOL */ && arg &&
        !memcmp(arg, "eth0", 5)) {
        unsigned *value = *(unsigned **)((char *)arg + 16);

        if (value && value[0] == 0x0A /* ETHTOOL_GLINK */) {
            value[1] = 1;
            return 0;
        }
    }
    if (!dev) {
        return network_ioctl(fd, req, arg, real);
    }
    if (is_fb(fd)) {
        return fb_ioctl(req, arg);
    }
    if (is_spidev(fake_spi[fd])) {
        return spidev_ioctl(fake_spi[fd], req, arg);
    }
    if (dev == GPIO_LINES_NAME || !strncmp(dev, "/dev/gpiochip", 13)) {
        return gpio_ioctl(fd, dev, req, arg);
    }
    if (fake_spi[fd] && ((req >> 8) & 0xFF) == 'p') {
        return spi_ioctl(fake_spi[fd], req, arg);
    }
    if (dev == FAKE_DEVS[SNDCTL].path) {
        return ((req >> 8) & 0xFF) == 'U' ? midi_ctl_ioctl(req, arg) : midi_errno(ENOTTY_);
    }
    if (dev == FAKE_DEVS[SNDMIDI].path) {
        return ((req >> 8) & 0xFF) == 'W' ? midi_dev_ioctl(fd, req, arg) : midi_errno(ENOTTY_);
    }
    fprintf(stderr, "[djsdev] ioctl(%s, 0x%lx, %p) = 0\n", dev, req, arg);
    return 0;
}

int __ioctl_time64(int fd, unsigned long req, ...)
{
    void *arg;
    va_list ap;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    return ioctl(fd, req, arg);
}

ssize_t read(int fd, void *buf, size_t n)
{
    const char *dev = fake_fd(fd);
    Spi *s = dev ? fake_spi[fd] : 0;
    ssize_t r;

    if (!real_read) {
        real_read = dlsym(RTLD_NEXT, "read");
    }
    /* Like subucom_spi_read(): the latest reply, and clear "data ready". */
    if (s) {
        char drain[64];

        if (!s->on) {
            return 0;
        }
        while (recv(fd, drain, sizeof(drain), MSG_DONTWAIT) > 0) {
        }
        if (n > SPI_FRAME) {
            return -1;
        }
        memcpy(buf, s->rx, n);
        return n;
    }
    r = real_read(fd, buf, n);
    /* gpiodrv is polled constantly: log it once. */
    if (dev && dev != GPIO_LINES_NAME && (dev != FAKE_DEVS[GPIODRV].path || !gpio_logged++)) {
        fprintf(stderr, "[djsdev] read(%s, %u) = %d\n", dev, n, r);
    }
    return r;
}

ssize_t __read_chk(int fd, void *buf, size_t n, size_t room)
{
    static ssize_t (*real)(int, void *, size_t, size_t);

    if (n <= room) {
        return read(fd, buf, n);
    }
    if (!real) {
        real = dlsym(RTLD_NEXT, "__read_chk");
    }
    return real(fd, buf, n, room);     /* which ends the program */
}

ssize_t write(int fd, const void *buf, size_t n)
{
    const char *dev = fake_fd(fd);
    ssize_t r;

    if (!real_write) {
        real_write = dlsym(RTLD_NEXT, "write");
    }
    if (dev == FAKE_DEVS[SNDMIDI].path) {
        return midi_write(fd, buf, n);
    }
    /* A message for the queue, from whichever process. */
    if (dev && queue_of(dev) >= 0) {
        queue_put(queue_of(dev), buf, n);
        return n;
    }
    r = real_write(fd, buf, n);
    if (dev) {
        fprintf(stderr, "[djsdev] write(%s, %u) = %d\n", dev, n, r);
        dump("  wr", buf, n);
    }
    return r;
}

/* UDPRecvManager opens socket(AF_PACKET, SOCK_RAW, ETH_P_IP),
 * which needs CAP_NET_RAW. When it fails the app carries on with -1 and
 * crashes. Give it a socket instead, and accept bind/setsockopt/
 * ioctl on it. What arrives on it is Pro DJ Link, as the app sees it on a
 * unit: the broadcasts on UDP 50000 (a deck announcing itself), 50001
 * (beats) and 50002 (a deck's status), which this listens to on the host
 * side with ordinary sockets (sharing the ports) and hands to every such
 * socket as the Ethernet frame a raw packet socket would have given it
 * (without its header for a datagram socket, zero MAC, the sender's IP and port, the datagram as it came). So decks on
 * the host's network, or on its loopback (a program sending fake ones: the
 * djs1000-mods project's tests/fakedecks.py), are seen by the app, and by
 * anything else in it that reads the network. Only receiving: the app does
 * not announce itself. */
#define AF_PACKET 17
static const char PACKET_NAME[] = "AF_PACKET socket";
#define PACKET_FDS 8
static volatile int packet_fd[PACKET_FDS];      /* our end of each stand-in, or 0 */
static volatile int packet_cooked[PACKET_FDS];  /* SOCK_DGRAM: no link header */
/* Which of the app's sockets are bound to the Pro DJ Link ports (50000-50002),
 * and what arrives on them: each kind of packet (port, type byte at 0x0a,
 * size class) is logged once, so that the log says what the app was given. */
static int link_port[MAX_FD];
static unsigned char link_seen[3][256][4];
static int link_started;
static unsigned char own_ip[4];
static int own_ip_known;

extern ssize_t recvfrom(int fd, void *buf, size_t n, int flags, void *addr, unsigned *len);

static unsigned ip_checksum(const unsigned char *h, int n)
{
    unsigned sum = 0;
    int i;

    for (i = 0; i + 1 < n; i += 2) {
        sum += h[i] << 8 | h[i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return ~sum & 0xffff;
}

/* A datagram as an Ethernet frame: broadcast to a zero MAC, IPv4 to
 * 255.255.255.255, UDP without a checksum. */
static int link_frame(unsigned char *out, int port, const unsigned char *from_ip,
                      const unsigned char *from_port, const unsigned char *data, int n)
{
    int ip_len = 20 + 8 + n, i;
    unsigned sum;

    for (i = 0; i < 6; i++) {
        out[i] = 0xff;
        out[6 + i] = 0;
    }
    out[11] = 0x01;
    out[12] = 0x08;
    out[13] = 0x00;
    out[14] = 0x45;
    out[15] = 0;
    out[16] = ip_len >> 8;
    out[17] = ip_len;
    out[18] = out[19] = out[20] = out[21] = 0;
    out[22] = 64;
    out[23] = 17;
    out[24] = out[25] = 0;
    for (i = 0; i < 4; i++) {
        out[26 + i] = from_ip[i];
        out[30 + i] = 0xff;
    }
    sum = ip_checksum(out + 14, 20);
    out[24] = sum >> 8;
    out[25] = sum;
    out[34] = from_port[0];
    out[35] = from_port[1];
    out[36] = port >> 8;
    out[37] = port;
    out[38] = (8 + n) >> 8;
    out[39] = 8 + n;
    out[40] = out[41] = 0;
    for (i = 0; i < n; i++) {
        out[42 + i] = data[i];
    }
    return 14 + ip_len;
}

/* The feed: with DJSDEV_TAP set (address:port, as start.py sets it with a DJ adapter), a copy of each Pro DJ Link
 * datagram the app is given or sends goes there, one JSON object a UDP datagram, as Deckbench's captures keep them:
 * {"src": the sender, "port": the Pro DJ Link port, "hex": the datagram, "to": where it was sent, for the app's own}.
 * A Deckbench started with --feed watches the link through it and binds nothing of it, so it takes none of what the
 * players send to the unit's address (the master hand-off, sync, their status). Without DJSDEV_TAP, nothing. */
static volatile int tap_fd = -2;                /* -2: not looked at yet, -1: no feed */
static unsigned char tap_to[16];

static int tap_text(char *out, int at, const char *text)
{
    while (*text) {
        out[at++] = *text++;
    }
    return at;
}

static int tap_number(char *out, int at, unsigned v)
{
    char digits[12];
    int n = 0;

    do {
        digits[n++] = '0' + v % 10;
        v /= 10;
    } while (v);
    while (n) {
        out[at++] = digits[--n];
    }
    return at;
}

static int tap_ip(char *out, int at, const unsigned char ip[4])
{
    int i;

    for (i = 0; i < 4; i++) {
        if (i) {
            out[at++] = '.';
        }
        at = tap_number(out, at, ip[i]);
    }
    return at;
}

static void tap(const unsigned char from[4], int port, const unsigned char *data, int n, const unsigned char *to)
{
    static const char hex[] = "0123456789abcdef";
    ssize_t (*real)(int, const void *, size_t, int, const void *, unsigned);
    char out[3400];
    int at = 0, i;

    if (tap_fd == -2) {
        const char *value = getenv("DJSDEV_TAP");
        unsigned a, b, c, d, p;
        int fd = -1;

        if (value && sscanf(value, "%u.%u.%u.%u:%u", &a, &b, &c, &d, &p) == 5 && a < 256 && b < 256 && c < 256
            && d < 256 && p > 0 && p < 65536) {
            for (i = 0; i < 16; i++) {
                tap_to[i] = 0;
            }
            tap_to[0] = AF_INET;
            tap_to[2] = p >> 8;
            tap_to[3] = p;
            tap_to[4] = a, tap_to[5] = b, tap_to[6] = c, tap_to[7] = d;
            fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd >= 0) {
                fprintf(stderr, "[djsdev] Pro DJ Link: a copy of each datagram goes to %s (DJSDEV_TAP)\n", value);
            }
        }
        tap_fd = fd;
    }
    if (tap_fd < 0 || n <= 0 || n > 1600) {
        return;
    }
    at = tap_text(out, at, "{\"src\":\"");
    at = tap_ip(out, at, from);
    at = tap_text(out, at, "\",\"port\":");
    at = tap_number(out, at, (unsigned)port);
    at = tap_text(out, at, ",\"hex\":\"");
    for (i = 0; i < n; i++) {
        out[at++] = hex[data[i] >> 4];
        out[at++] = hex[data[i] & 15];
    }
    out[at++] = '"';
    if (to) {
        at = tap_text(out, at, ",\"to\":\"");
        at = tap_ip(out, at, to);
        out[at++] = '"';
    }
    out[at++] = '}';
    real = dlsym(RTLD_NEXT, "sendto");
    real(tap_fd, out, at, 0x4000 /* MSG_NOSIGNAL */ | 0x40 /* MSG_DONTWAIT */, tap_to, 16);
}

static void *link_listener(void *arg)
{
    int port = (int)(long)arg, one = 1, fd, i;
    unsigned char sa[16], buf[1400], frame[1500];

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return 0;
    }
    setsockopt(fd, 1 /* SOL_SOCKET */, 2 /* SO_REUSEADDR */, &one, sizeof(one));
    setsockopt(fd, 1, 15 /* SO_REUSEPORT */, &one, sizeof(one));
    for (i = 0; i < 16; i++) {
        sa[i] = 0;
    }
    sa[0] = AF_INET;
    sa[2] = port >> 8;
    sa[3] = port;
    if (bind(fd, sa, sizeof(sa)) != 0) {
        fprintf(stderr, "[djsdev] Pro DJ Link: cannot listen on UDP %d\n", port);
        close(fd);
        return 0;
    }
    if (fd < MAX_FD) link_port[fd] = 0;  /* ours: not what the app is given */
    fprintf(stderr, "[djsdev] Pro DJ Link: listening on UDP %d\n", port);
    for (;;) {
        unsigned alen = sizeof(sa);
        int n = recvfrom(fd, buf, sizeof(buf), 0, sa, &alen), len;
        static int first[3];

        if (n <= 0) {
            usleep(100000);
            continue;
        }
        if (!network_accept(sa + 4)) continue;
        if (!first[port - 50000]++) {
            fprintf(stderr, "[djsdev] Pro DJ Link: first datagram on UDP %d, %d bytes\n", port, n);
        }
        /* What comes from the unit's own address is its own broadcast looping
         * back, which a packet socket on a real network would not be given as an
         * incoming frame (the unit would be a player of its own network). Decks
         * are on other addresses: 127.0.0.n, or addresses of the host's network
         * of their own. (If the unit's address is not known: whatever is not
         * from the loopback.) */
        if ((own_ip_known ? (sa[4] == own_ip[0] && sa[5] == own_ip[1] && sa[6] == own_ip[2]
                            && sa[7] == own_ip[3])
                         : sa[4] != 127) &&
            (!network_selected() ||
             (n >= 20 && (!memcmp(buf + 11, "DJS-1000", 8) || !memcmp(buf + 12, "DJS-1000", 8))))) {
            static int dropped[3];

            if (!dropped[port - 50000]++) {
                fprintf(stderr, "[djsdev] Pro DJ Link: not passing the unit's own datagrams (UDP %d, from %d.%d.%d.%d)\n",
                        port, sa[4], sa[5], sa[6], sa[7]);
            }
            continue;
        }
        tap(sa + 4, port, buf, n, 0);         /* what the app is given, for a Deckbench that watches (DJSDEV_TAP) */
        len = link_frame(frame, port, sa + 4, sa + 2, buf, n);
        for (i = 0; i < PACKET_FDS; i++) {
            if (packet_fd[i]) {
                if (packet_cooked[i]) {
                    send(packet_fd[i], frame + 14, len - 14, MSG_DONTWAIT);
                } else {
                    send(packet_fd[i], frame, len, MSG_DONTWAIT);
                }
            }
        }
    }
}

static void find_own_ip(void)
{
    unsigned char ifr[40];
    int fd = socket(AF_INET, SOCK_DGRAM, 0), i;

    if (fd < 0) {
        return;
    }
    for (i = 0; i < 40; i++) {
        ifr[i] = 0;
    }
    ifr[0] = 'e';
    ifr[1] = 't';
    ifr[2] = 'h';
    ifr[3] = '0';
    if (ioctl(fd, 0x8915 /* SIOCGIFADDR */, ifr) == 0) {
        for (i = 0; i < 4; i++) {
            own_ip[i] = ifr[20 + i];
        }
        own_ip_known = 1;
        fprintf(stderr, "[djsdev] Pro DJ Link: the unit's address is %d.%d.%d.%d\n",
                own_ip[0], own_ip[1], own_ip[2], own_ip[3]);
    }
    close(fd);
}

static void start_link(void)
{
    static const int ports[] = { 50000, 50001, 50002 };
    pthread_t t;
    int i;

    if (link_started) {
        return;
    }
    link_started = 1;
    find_own_ip();
    for (i = 0; i < 3; i++) {
        pthread_create(&t, 0, link_listener, (void *)(long)ports[i]);
    }
}

int socket(int domain, int type, int proto)
{
    int (*real)(int, int, int) = dlsym(RTLD_NEXT, "socket");
    int sv[2], i;

    if (domain != AF_PACKET) {
        return real(domain, type, proto);
    }
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) {
        return -1;
    }
    if (sv[0] < MAX_FD) {
        fake_name[sv[0]] = PACKET_NAME;
        fake_peer[sv[0]] = sv[1];
        fake_spi[sv[0]] = 0;
    }
    fprintf(stderr, "[djsdev] socket(AF_PACKET, %d, 0x%x) = %d (stand-in)\n", type, proto, sv[0]);
    for (i = 0; i < PACKET_FDS; i++) {
        if (!packet_fd[i]) {
            packet_cooked[i] = type == SOCK_DGRAM;
            packet_fd[i] = sv[1];
            break;
        }
    }
    start_link();
    return sv[0];
}

/* The app opens display ":0.0" whatever DISPLAY says, which is the socket
 * /tmp/.X11-unix/X0. With DJSDEV_XDISPLAY=<n> that connection goes to display
 * n's abstract socket instead: an Xvfb started for the app, which under WSLg
 * cannot make a socket file (the folder is read-only there). */
int connect(int fd, const void *addr, unsigned len)
{
    int (*real)(int, const void *, unsigned) = dlsym(RTLD_NEXT, "connect");
    const unsigned char *a = addr;
    const char *n = getenv("DJSDEV_XDISPLAY");
    static const char X0[] = "/tmp/.X11-unix/X0";
    unsigned char to[64];
    unsigned at = 3, i;

    if (!n || !*n || !a || len < 2 + sizeof(X0) - 1 || a[0] != AF_UNIX || a[1] != 0) {
        return real(fd, addr, len);
    }
    i = a[2] ? 2 : 3;                   /* a path, or an abstract name */
    if (len < i + sizeof(X0) - 1 || memcmp(a + i, X0, sizeof(X0) - 1) ||
        (len > i + sizeof(X0) - 1 && a[i + sizeof(X0) - 1])) {
        return real(fd, addr, len);
    }
    memset(to, 0, sizeof(to));
    to[0] = AF_UNIX;
    memcpy(to + at, X0, sizeof(X0) - 2);            /* "@/tmp/.X11-unix/X" */
    at += sizeof(X0) - 2;
    while (*n && at < sizeof(to) - 1) {
        to[at++] = *n++;
    }
    fprintf(stderr, "[djsdev] connect(display :0) -> the display %s\n", getenv("DJSDEV_XDISPLAY"));
    return real(fd, to, at);
}

int bind(int fd, const void *addr, unsigned len)
{
    int (*real)(int, const void *, unsigned) = dlsym(RTLD_NEXT, "bind");
    const unsigned char *a = addr;
    int r;

    if (fake_fd(fd) == PACKET_NAME) {
        return 0;
    }
    r = real(fd, addr, len);
    if (r == 0 && fd >= 0 && fd < MAX_FD && a && len >= 8 && a[0] == AF_INET) {
        int port = a[2] << 8 | a[3];

        if (port >= 50000 && port <= 50002) {
            link_port[fd] = port;
            fprintf(stderr, "[djsdev] the app bound fd %d to UDP %d\n", fd, port);
        }
    }
    return r;
}

ssize_t recvfrom(int fd, void *buf, size_t n, int flags, void *addr, unsigned *alen)
{
    ssize_t (*real)(int, void *, size_t, int, void *, unsigned *) = dlsym(RTLD_NEXT, "recvfrom");
    ssize_t r = real(fd, buf, n, flags, addr, alen);

    if (r > 0 && fd >= 0 && fd < MAX_FD && link_port[fd] > 0 && addr && ((unsigned char *)addr)[0] == AF_INET) {
        tap((unsigned char *)addr + 4, link_port[fd], buf, (int)r, 0);     /* sent to the unit's own sockets */
    }
    if (r > 0x0a && fd >= 0 && fd < MAX_FD && link_port[fd] > 0) {
        int port = link_port[fd] - 50000, kind = ((unsigned char *)buf)[0x0a];
        int size = r > 0x200 ? 3 : r > 0x100 ? 2 : r > 0x40 ? 1 : 0;

        if (!link_seen[port][kind][size]) {
            link_seen[port][kind][size] = 1;
            fprintf(stderr, "[djsdev] the app received on UDP %d: type 0x%02x, %d bytes\n",
                    50000 + port, kind, (int)r);
        }
    }
    return r;
}

/* What the app sends on the Pro DJ Link ports, once for each kind. */
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const void *addr, unsigned alen)
{
    ssize_t (*real)(int, const void *, size_t, int, const void *, unsigned) = dlsym(RTLD_NEXT, "sendto");

    if (addr && alen >= 8 && n > 0x0a && ((const unsigned char *)addr)[0] == AF_INET) {
        const unsigned char *a = addr;
        int port = a[2] << 8 | a[3], kind = ((const unsigned char *)buf)[0x0a];

        if (port >= 50000 && port <= 50002) {
            static unsigned char sent[3][256];
            unsigned char me[4];

            if (network_ip("DJSDEV_ADDRESS", me) || (own_ip_known && memcpy(me, own_ip, 4))) {
                tap(me, port, buf, (int)n, a + 4);        /* what the unit sends, for the watching Deckbench */
            }

            if (!sent[port - 50000][kind]++) {
                fprintf(stderr, "[djsdev] the app sends to %d.%d.%d.%d:%d: type 0x%02x, %d bytes\n",
                        a[4], a[5], a[6], a[7], port, kind, (int)n);
            }
            if (alen >= 16 && network_selected())
                return network_send(fd, buf, n, flags, addr, alen, dlsym(RTLD_NEXT, "sendmsg"));
        }
    }
    return real(fd, buf, n, flags, addr, alen);
}

int setsockopt(int fd, int level, int name, const void *val, unsigned len)
{
    int (*real)(int, int, int, const void *, unsigned) = dlsym(RTLD_NEXT, "setsockopt");

    return fake_fd(fd) == PACKET_NAME ? 0 : real(fd, level, name, val, len);
}

/* ALSA endpoints exposed by the board. The deck link carries the master,
 * phones and external input in stereo. The SP-16 also uses a second
 * stereo pair for the analog filter, which otherwise terminates at null. */
enum { FORMAT_S16_LE = 2, FORMAT_S24_LE = 6, FORMAT_FLOAT_LE = 14 };
enum { MASTER, PHONES, INPUT, FILTER_SEND, FILTER_RETURN };

/* `format` is the one the stock app uses. `also` holds other formats the
 * endpoint takes (bit 1 << format): apps of the SP-16 community ask for
 * S24_LE or S16_LE on the AK4452 pairs, where the stock app uses float. */
typedef struct {
    const char *name;
    int stream, channels, format, role;
    unsigned also;
} PcmProfile;

#define FORMATS_AK4452 ((1u << FORMAT_S24_LE) | (1u << FORMAT_S16_LE))

#if DJSDEV_SP16
static const PcmProfile pcm_profiles[] = {
    {"hw:ak4458audio,0", 0, 16, FORMAT_S16_LE, MASTER, 0},
    {"hw:ak4452audio,0", 0, 2, FORMAT_FLOAT_LE, PHONES, FORMATS_AK4452},
    {"hw:ak4452audio,1", 0, 2, FORMAT_FLOAT_LE, FILTER_SEND, FORMATS_AK4452},
    {"hw:ak4452audio,0", 1, 2, FORMAT_FLOAT_LE, INPUT, FORMATS_AK4452},
    {"hw:ak4452audio,1", 1, 2, FORMAT_FLOAT_LE, FILTER_RETURN, FORMATS_AK4452},
};
#else
static const PcmProfile pcm_profiles[] = {
    {"hw:ak4452audio,1", 0, 2, FORMAT_S24_LE, MASTER, 0},
    {"hw:ak4452audio,0", 0, 2, FORMAT_S24_LE, PHONES, 0},
    {"hw:ak4452audio,0", 1, 2, FORMAT_S24_LE, INPUT, 0},
};
#endif

static inline int format_bytes(int format)
{
    return format == FORMAT_S16_LE ? 2 : 4;    /* S24_LE: 24 bits in a 32-bit word */
}

typedef struct {
    long long due;
    unsigned fraction;
} PcmClock;

typedef struct {
    void *handle;
    const PcmProfile *profile;
    int format;    /* the one the app set: the profile's, or one of its `also` */
    void *params;
    int nonblock;  /* opened, or since set, not to wait */
    PcmClock clock;
} StandPcm;

#define STAND_PCMS 16
static StandPcm stand_pcm[STAND_PCMS];
static volatile int pcm_busy;

static void lock_pcms(void)
{
    while (__sync_lock_test_and_set(&pcm_busy, 1)) {
    }
}

static void unlock_pcms(void)
{
    __sync_lock_release(&pcm_busy);
}

static StandPcm *find_pcm(void *handle)
{
    int i;

    for (i = 0; handle && i < STAND_PCMS; i++) {
        if (__atomic_load_n(&stand_pcm[i].handle, __ATOMIC_ACQUIRE) == handle) {
            return &stand_pcm[i];
        }
    }
    return 0;
}

int snd_pcm_open(void **pcm, const char *name, int stream, int mode)
{
    int (*real)(void **, const char *, int, int) = dlsym(RTLD_NEXT, "snd_pcm_open");
    const PcmProfile *profile;
    const char *to;
    unsigned i;
    int result;

    for (i = 0; name && i < sizeof(pcm_profiles) / sizeof(*pcm_profiles); i++) {
        if (pcm_profiles[i].stream == stream && !strcmp(name, pcm_profiles[i].name)) {
            break;
        }
    }
    if (!name || i == sizeof(pcm_profiles) / sizeof(*pcm_profiles)) {
        return real(pcm, name, stream, mode);
    }
    profile = &pcm_profiles[i];
    to = getenv("DJSDEV_PCM");
    if (!to || !*to) {
        to = "null";
    }
    result = real(pcm, to, stream, mode);
    if (result < 0 && !strcmp(to, "null")) {
        /* An app that brings its own ALSA may have no "null" in its configuration: made without one. */
        int (*null_open)(void **, const char *, int, int) = dlsym(RTLD_NEXT, "snd_pcm_null_open");

        if (null_open) {
            result = null_open(pcm, to, stream, mode);
        }
    }
    if (result >= 0) {
        lock_pcms();
        for (i = 0; i < STAND_PCMS && stand_pcm[i].handle; i++) {
        }
        if (i == STAND_PCMS) {
            int (*real_close)(void *) = dlsym(RTLD_NEXT, "snd_pcm_close");

            unlock_pcms();
            real_close(*pcm);
            return -24;    /* EMFILE */
        }

        StandPcm *stand = &stand_pcm[i];

        stand->profile = profile;
        stand->format = profile->format;
        stand->params = 0;
        stand->nonblock = mode & 1;    /* SND_PCM_NONBLOCK */
        stand->clock = (PcmClock){0, 0};
        __atomic_store_n(&stand->handle, *pcm, __ATOMIC_RELEASE);
        unlock_pcms();
    }
    fprintf(stderr, "[djsdev] snd_pcm_open(%s, %s) -> %s = %d (%d channels, format %d)\n",
            name, stream ? "capture" : "playback", to, result, profile->channels, profile->format);
    return result;
}

/* The stock apps pace their playback streams on one thread. The master
 * write is the clock for that thread, so the writes to other outputs do
 * not accumulate extra delays. SP-16 capture runs on separate threads. */
#define RATE 44100
static PcmClock master_clock;
/*
 * The guest's clock is the host's (WSL's), which can run several percent away from the clock of the sound card the deck
 * plays on (measured 7 % fast, 2026-10-30): time in the app, its sequencer included, then runs that much off and the
 * deck's sound piles up or runs dry. A deck that plays the sound says, in parts per million, how much longer (or shorter)
 * a block is to take here so that what waits on its side stays where it wants it ("pace <ppm>"): the sound card is the
 * clock, as the DAC is on the unit. 0 with no such deck. (pace_ppm is declared with the rings, the deck's reader sets it.)
 */
static unsigned long stat_frames;
static float stat_peak;
static long long stat_us;

/* Sleep to an absolute deadline, resetting after a stall. The time is
 * measured in 65536ths of a microsecond to keep rounding from drifting. */
static void pcm_wait(PcmClock *clock, long long now, unsigned long frames)
{
    unsigned long us = frames * 1000000ul;
    unsigned block = ((us / RATE) << 16) + ((us % RATE) << 16) / RATE;
    unsigned scale = (unsigned)(65536 + (pace_ppm * 4295 >> 16));
    unsigned long long time = ((unsigned long long)block * scale >> 16) + clock->fraction;

    if (clock->due < now - 100000) {
        clock->due = now;
    }
    clock->due += (long long)(time >> 16);
    clock->fraction = (unsigned)time & 0xFFFF;
    if (clock->due > now) {
        usleep((unsigned)(clock->due - now));
    }
}

/* frames of sound for output ch (0 master, 1 headphones): left and right are
 * `step` floats apart. The master's sets the pace. */
static void audio_put(int ch, const float *l, const float *r, unsigned step, unsigned long frames)
{
    long long now;
    unsigned long i;
    unsigned w = ring_w[ch];

    if (ch) {
        for (i = 0; i < frames; i++, l += step, r += step, w++) {
            ring[ch][(w % RING_FRAMES) * 2] = *l;
            ring[ch][(w % RING_FRAMES) * 2 + 1] = *r;
        }
        ring_w[ch] = w;
        return;
    }
    now = now_us();

    for (i = 0; i < frames; i++, l += step, r += step) {
        float a = *l < 0 ? -*l : *l, b = *r < 0 ? -*r : *r;

        ring[0][(w % RING_FRAMES) * 2] = *l;
        ring[0][(w % RING_FRAMES) * 2 + 1] = *r;
        w++;
        if (a > stat_peak) {
            stat_peak = a;
        }
        if (b > stat_peak) {
            stat_peak = b;
        }
    }
    ring_w[0] = w;

    pcm_wait(&master_clock, now, frames);

    stat_frames += frames;
    if (now - stat_us >= 10000000) {
        if (stat_us && (stat_peak > 0.0001f || getenv("DJSDEV_AUDIO_LOG"))) {
            fprintf(stderr, "[djsdev] audio: %lu frames in %u ms, peak %d/1000\n",
                    stat_frames, (unsigned)(now - stat_us) / 1000, (int)(stat_peak * 1000));
        }
        stat_us = now;
        stat_frames = 0;
        stat_peak = 0;
    }
}

/* Keep ALSA's null device from accepting a format the board would reject.
 * In particular, the DJS app tries float first but the board uses S24_LE. */
int snd_pcm_hw_params_set_format(void *pcm, void *params, int format)
{
    int (*real)(void *, void *, int) = dlsym(RTLD_NEXT, "snd_pcm_hw_params_set_format");
    StandPcm *stand = find_pcm(pcm);
    int result;

    if (stand && format != stand->profile->format
        && (format < 0 || format > 31 || !(stand->profile->also & (1u << format)))) {
        return -22;    /* EINVAL */
    }
    result = real(pcm, params, format);
    if (stand && result >= 0) {
        stand->format = format;
        if (format != stand->profile->format) {
            fprintf(stderr, "[djsdev] %s %s takes format %d\n", stand->profile->name,
                    stand->profile->stream ? "capture" : "playback", format);
        }
    }
    return result;
}

#if DJSDEV_SP16
/* The app reports eight logical AK4458 channels. Check the width it
 * actually requests from ALSA before reading its sixteen S16 slots. */
int snd_pcm_hw_params_set_channels(void *pcm, void *params, unsigned channels)
{
    int (*real)(void *, void *, unsigned) = dlsym(RTLD_NEXT, "snd_pcm_hw_params_set_channels");
    StandPcm *stand = find_pcm(pcm);
    int result;

    if (stand && channels != (unsigned)stand->profile->channels) {
        fprintf(stderr, "[djsdev] %s requested %u channels, expected %d\n",
                stand->profile->name, channels, stand->profile->channels);
        return -22;    /* EINVAL */
    }
    result = real(pcm, params, channels);
    if (stand && result >= 0) {
        fprintf(stderr, "[djsdev] %s %s set to %u ALSA channels\n",
                stand->profile->name, stand->profile->stream ? "capture" : "playback", channels);
    }
    return result;
}
#endif

/* S24_LE frames as floats, for the deck, a block at a time: left and right
 * are `step` words apart. */
static void audio_put_s24(int ch, const int *l, const int *r, unsigned step, unsigned long frames)
{
    static float f[2 * 1024];
    unsigned long i, n;

    while (frames) {
        n = frames < 1024 ? frames : 1024;
        for (i = 0; i < n; i++, l += step, r += step) {
            f[2 * i] = (float)(*l << 8 >> 8) * (1.0f / 8388608.0f);
            f[2 * i + 1] = (float)(*r << 8 >> 8) * (1.0f / 8388608.0f);
        }
        audio_put(ch, f, f + 1, 2, n);
        frames -= n;
    }
}

/* Interleaved stereo S16_LE frames as floats, for the deck. */
static inline void audio_put_s16(int ch, const short *samples, unsigned long frames)
{
    float f[2 * 256];

    while (frames) {
        unsigned long i, n = frames < 256 ? frames : 256;

        for (i = 0; i < 2 * n; i++) {
            f[i] = samples[i] * (1.0f / 32768.0f);
        }
        audio_put(ch, f, f + 1, 2, n);
        samples += 2 * n;
        frames -= n;
    }
}

/* SP-16 main is a 16-channel stream. Channels 12 and 14 carry MAIN,
 * 8 and 10 OUT 3-4, 4 and 6 OUT 5-6, 0 and 2 OUT 7-8. The master stream
 * carries the pair `out` chose (sp16_out). */
static void audio_put_sp16(const short *samples, unsigned long frames)
{
    float stereo[2 * 64];
    int left = 12 - 4 * sp16_out;

    while (frames) {
        unsigned long i, count = frames < 64 ? frames : 64;

        for (i = 0; i < count; i++, samples += 16) {
            stereo[2 * i] = samples[left] * (1.0f / 32768.0f);
            stereo[2 * i + 1] = samples[left + 2] * (1.0f / 32768.0f);
        }
        audio_put(0, stereo, stereo + 1, 2, count);
        frames -= count;
    }
}

long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    long (*real)(void *, const void *, unsigned long) = dlsym(RTLD_NEXT, "snd_pcm_writei");

    StandPcm *stand = find_pcm(pcm);

    if (stand && stand->profile->role <= PHONES) {
        int role = stand->profile->role;
        if (!DJSDEV_SP16) {
            audio_put_s24(role, buf, (const int *)buf + 1, 2, frames);
        } else if (role == MASTER) {
            audio_put_sp16(buf, frames);
        } else if (stand->format == FORMAT_S24_LE) {
            audio_put_s24(role, buf, (const int *)buf + 1, 2, frames);
        } else if (stand->format == FORMAT_S16_LE) {
            audio_put_s16(role, buf, frames);
        } else {
            audio_put(role, buf, (const float *)buf + 1, 2, frames);
        }
    }
    return real(pcm, buf, frames);
}

/* How much input waits, by the clock snd_pcm_readi() keeps. The "null" device always has a full buffer, and an app
 * that reads until none is left would never be done. The stock apps do not, and keep its answer. */
long snd_pcm_avail_update(void *pcm)
{
    long (*real)(void *) = dlsym(RTLD_NEXT, "snd_pcm_avail_update");
    StandPcm *stand = find_pcm(pcm);
    long size = real(pcm), waiting;
    long long now, late;

    if (!stand || !stand->profile->stream || !k612() || size <= 0) {
        return size;
    }
    now = now_us();
    if (!stand->clock.due) {
        stand->clock.due = now;
    }
    late = now - stand->clock.due;
    waiting = late <= 0 ? 0 : late > 100000 ? size : (long)late * (RATE / 100) / 10000;
    return waiting < size ? waiting : size;
}

/* The input. The app reads interleaved frames and takes each sample as 24
 * bits in a 32-bit word on the DJS and float on the SP-16. Deliver the
 * deck's stereo input, or silence when there is not enough. Drop the oldest
 * frames when the deck's clock runs ahead of the app's. With DJSDEV_IN_DELAY
 * (frames) the input stays that much behind the deck, give or take 128. */
long snd_pcm_readi(void *pcm, void *buf, unsigned long frames)
{
    long (*real)(void *, void *, unsigned long) = dlsym(RTLD_NEXT, "snd_pcm_readi");
    StandPcm *stand = find_pcm(pcm);
    unsigned long i;
    unsigned r, have;

    if (!stand || !stand->profile->stream) {
        return real(pcm, buf, frames);
    }
    if (k612() && stand->nonblock) {
        long waiting = snd_pcm_avail_update(pcm);

        if (waiting <= 0) {
            return waiting ? waiting : -11;    /* EAGAIN */
        }
        frames = frames < (unsigned long)waiting ? frames : (unsigned long)waiting;
    }
    if (DJSDEV_SP16 || k612()) {    /* the stock DJS app reads on the thread its master paces */
        pcm_wait(&stand->clock, now_us(), frames);
        if (stand->profile->role == FILTER_RETURN) {
            memset(buf, 0, frames * 2 * format_bytes(stand->format));
            return frames;
        }
    }
    r = in_r;
    have = in_w - r;
    if (in_delay < 0) {
        const char *e = getenv("DJSDEV_IN_DELAY");
        in_delay = e ? atoi(e) : 0;
        if (in_delay < 0 || in_delay > RING_FRAMES / 4) {
            in_delay = 0;
        }
    }
    if (in_delay) {
        /* A steady delay, for timing tests. Far off, as at the start, jump to
         * it. Near it, drop or repeat one frame every other read, a slight
         * resample that keeps the deck's clicks whole. */
        in_step++;
        if (have > (unsigned)in_delay + 2048) {
            r = in_w - in_delay;
        } else if (have > (unsigned)in_delay + 128 && (in_step & 1)) {
            r++;
        } else if (have + 128 < (unsigned)in_delay && have >= frames && (in_step & 1)) {
            r--;
        }
        have = in_w - r;
    } else if (have > RING_FRAMES / 4) {    /* over 90 ms waiting: catch up */
        r = in_w - RING_FRAMES / 16;
        have = in_w - r;
    }
    for (i = 0; i < frames; i++) {
        int left = 0, right = 0;
        if (have >= frames) {
            left = in_ring[(r % RING_FRAMES) * 2];
            right = in_ring[(r % RING_FRAMES) * 2 + 1];
            r++;
        }
        if (DJSDEV_SP16 && stand->format == FORMAT_S16_LE) {
            short *out = buf;
            out[2 * i] = (short)left;
            out[2 * i + 1] = (short)right;
        } else if (DJSDEV_SP16 && stand->format == FORMAT_FLOAT_LE) {
            float *out = buf;
            out[2 * i] = left * (1.0f / 32768.0f);
            out[2 * i + 1] = right * (1.0f / 32768.0f);
        } else {
            int *out = buf;
            out[2 * i] = left * 256;
            out[2 * i + 1] = right * 256;
        }
    }
    in_r = r;
    return frames;
}

int snd_pcm_wait(void *pcm, int timeout)
{
    int (*real)(void *, int) = dlsym(RTLD_NEXT, "snd_pcm_wait");
    StandPcm *stand = find_pcm(pcm);
    int ms;

    if (!stand || !stand->profile->stream || !k612()) {
        return real(pcm, timeout);
    }
    for (ms = 0; snd_pcm_avail_update(pcm) < 64; ms++) {
        if (timeout >= 0 && ms >= timeout) {
            return 0;
        }
        usleep(1000);
    }
    return 1;
}

long snd_pcm_writen(void *pcm, void **bufs, unsigned long frames)
{
    long (*real)(void *, void **, unsigned long) = dlsym(RTLD_NEXT, "snd_pcm_writen");

    StandPcm *stand = find_pcm(pcm);

    if (!DJSDEV_SP16 && stand && stand->profile->role <= PHONES) {
        audio_put_s24(stand->profile->role, bufs[0], bufs[1], 1, frames);
    }
    return real(pcm, bufs, frames);
}

int snd_pcm_nonblock(void *pcm, int nonblock)
{
    int (*real)(void *, int) = dlsym(RTLD_NEXT, "snd_pcm_nonblock");
    StandPcm *stand = find_pcm(pcm);
    int result = real(pcm, nonblock);

    if (stand && result >= 0) {
        stand->nonblock = nonblock == 1;    /* 2 is SND_PCM_ABORT */
    }
    return result;
}

int snd_pcm_close(void *pcm)
{
    int (*real)(void *) = dlsym(RTLD_NEXT, "snd_pcm_close");
    StandPcm *stand;

    lock_pcms();
    stand = find_pcm(pcm);
    if (stand) {
        stand->params = 0;
        __atomic_store_n(&stand->handle, 0, __ATOMIC_RELEASE);
    }
    unlock_pcms();
    return real(pcm);
}

int snd_pcm_hw_params_any(void *pcm, void *params)
{
    int (*real)(void *, void *) = dlsym(RTLD_NEXT, "snd_pcm_hw_params_any");
    int result = real(pcm, params);
    StandPcm *stand;
    int i;

    lock_pcms();
    for (i = 0; i < STAND_PCMS; i++) {
        if (stand_pcm[i].params == params) {
            stand_pcm[i].params = 0;
        }
    }
    stand = find_pcm(pcm);
    if (stand && result >= 0) {
        stand->params = params;
    }
    unlock_pcms();
    return result;
}

static int pcm_channels(const void *params)
{
    int i, channels = 0;

    lock_pcms();
    for (i = 0; i < STAND_PCMS; i++) {
        if (params && stand_pcm[i].params == params) {
            channels = stand_pcm[i].profile->channels;
            break;
        }
    }
    unlock_pcms();
    return channels;
}

int snd_pcm_hw_params_get_channels_min(const void *params, unsigned *val)
{
    int (*real)(const void *, unsigned *) = dlsym(RTLD_NEXT, "snd_pcm_hw_params_get_channels_min");
    int channels = pcm_channels(params);

    if (!channels) {
        return real(params, val);
    }
    *val = channels;
    return 0;
}

int snd_pcm_hw_params_get_channels_max(const void *params, unsigned *val)
{
    int (*real)(const void *, unsigned *) = dlsym(RTLD_NEXT, "snd_pcm_hw_params_get_channels_max");
    int channels = pcm_channels(params);

    if (!channels) {
        return real(params, val);
    }
    *val = channels;
    return 0;
}

/* Unmounting needs privileges the app does not have here. The drive is a
 * folder anyway. */
int umount2(const char *path, int flags)
{
    int (*real)(const char *, int) = dlsym(RTLD_NEXT, "umount2");

    if (path && !strncmp(path, "/media/", 7)) {
        fprintf(stderr, "[djsdev] umount(%s) = 0\n", path);
        return 0;
    }
    return real(path, flags);
}

int umount(const char *path)
{
    return umount2(path, 0);
}

int close(int fd)
{
    int (*real)(int) = dlsym(RTLD_NEXT, "close");

    if (fake_fd(fd)) {
        fprintf(stderr, "[djsdev] close(%s)\n", fake_name[fd]);
        if (fake_peer[fd] >= 0) {
            dev_note(fd, fake_name[fd], 0);
        }
        if (fake_name[fd] == GPIO_LINES_NAME) {
            gpio_close(fd);
        }
        if (fake_spi[fd]) {
            fake_spi[fd]->on = 0;
        }
        int q;

        for (q = 0; q < QUEUES; q++) {
            if (fd == queue_fd[q]) {
                queue_fd[q] = -1;
            }
        }
        fake_name[fd] = 0;
        fake_spi[fd] = 0;
        {
            int p;

            for (p = 0; p < PACKET_FDS; p++) {
                if (fake_peer[fd] > 0 && packet_fd[p] == fake_peer[fd]) {
                    packet_fd[p] = 0;
                }
            }
        }
        if (fake_peer[fd] >= 0) {
            real(fake_peer[fd]);
        }
    }
    return real(fd);
}

/* A slot's guest keeps to its own processes. With proot (scripts/run.sh) every
 * slot sees the host's /proc, so a program that looks for the official app by
 * walking /proc (a boot menu that stops it) would find and signal another
 * slot's too. Each process of a slot carries the slot's DJSDEV_TAG in its
 * environment: the numbered entries of /proc whose process has another tag
 * are skipped, and kill() of such a process fails as if it were gone. A
 * session without a slot has no tag, and its processes are those without one
 * (the host's own included), so it cannot reach a slot's either. */
#define ESRCH 3
#define PROC_DIRS 16
static void *proc_dir[PROC_DIRS];

static const char *own_tag(void)
{
    const char *tag = getenv("DJSDEV_TAG");

    return tag ? tag : "";
}

/* Whether process `pid` is of this session: its DJSDEV_TAG is ours, or both
 * have none. A process whose environment cannot be read is taken as ours
 * (another user's: nothing tells otherwise). */
static int in_slot(int pid)
{
    int (*real_open)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    ssize_t (*real_read)(int, void *, size_t) = dlsym(RTLD_NEXT, "read");
    int (*real_close)(int) = dlsym(RTLD_NEXT, "close");
    static const char key[] = "DJSDEV_TAG=";
    const char *tag = own_tag();
    char path[32], env[8192], *p;
    ssize_t n, got = 0;
    int fd, i = 0, digits[12], d = 0;

    do {
        digits[d++] = pid % 10;
        pid /= 10;
    } while (pid && d < 12);
    for (p = "/proc/"; *p; p++) {
        path[i++] = *p;
    }
    while (d) {
        path[i++] = (char)('0' + digits[--d]);
    }
    for (p = "/environ"; *p; p++) {
        path[i++] = *p;
    }
    path[i] = 0;
    fd = real_open(path, 0);
    if (fd < 0) {
        return 1;
    }
    while (got < (ssize_t)sizeof(env) - 1 && (n = real_read(fd, env + got, sizeof(env) - 1 - got)) > 0) {
        got += n;
    }
    real_close(fd);
    env[got] = 0;
    for (p = env; p < env + got; p += strlen(p) + 1) {
        if (!strncmp(p, key, sizeof(key) - 1)) {
            return !strcmp(p + sizeof(key) - 1, tag);
        }
    }
    return !*tag;    /* no tag: a process of a session without a slot (or the host's) */
}

static int numbered(const char *name)
{
    if (!*name) {
        return 0;
    }
    for (; *name; name++) {
        if (*name < '0' || *name > '9') {
            return 0;
        }
    }
    return 1;
}

void *opendir(const char *path)
{
    void *(*real)(const char *) = dlsym(RTLD_NEXT, "opendir");
    char other[256];
    void *dir = real(path612(path, other, sizeof(other)));
    int i;

    if (dir && path && (!strcmp(path, "/proc") || !strcmp(path, "/proc/"))) {
        for (i = 0; i < PROC_DIRS; i++) {
            if (__sync_bool_compare_and_swap(&proc_dir[i], 0, dir)) {
                break;
            }
        }
    }
    return dir;
}

int closedir(void *dir)
{
    int (*real)(void *) = dlsym(RTLD_NEXT, "closedir");
    int i;

    for (i = 0; dir && i < PROC_DIRS; i++) {
        __sync_bool_compare_and_swap(&proc_dir[i], dir, 0);
    }
    return real(dir);
}

static int is_proc_dir(void *dir)
{
    int i;

    for (i = 0; dir && i < PROC_DIRS; i++) {
        if (proc_dir[i] == dir) {
            return 1;
        }
    }
    return 0;
}

void *readdir64(void *dir);

/* glibc 2.13 on 32-bit ARM: d_name follows d_ino, d_off, d_reclen and d_type,
 * at byte 11 of a struct dirent and byte 19 of a struct dirent64. */
void *readdir(void *dir)
{
    void *(*real)(void *) = dlsym(RTLD_NEXT, "readdir");
    char *e;

    if (k612()) {
        /* The host's offsets need 64 bits on ext4, where a 32-bit kernel's do not, and a newer C library then ends the
         * list. The longer entry holds the same, and is made the short one in its place. */
        e = readdir64(dir);
        if (e) {
            memcpy(e + 4, e + 8, 4);                /* d_off, cut */
            memmove(e + 8, e + 16, 3);              /* d_reclen, d_type */
            memmove(e + 11, e + 19, strlen(e + 19) + 1);
        }
        return e;
    }
    do {
        e = real(dir);
    } while (e && is_proc_dir(dir) && numbered(e + 11) && !in_slot(atoi(e + 11)));
    return e;
}

void *readdir64(void *dir)
{
    void *(*real)(void *) = dlsym(RTLD_NEXT, "readdir64");
    char *e;

    do {
        e = real(dir);
    } while (e && is_proc_dir(dir) && numbered(e + 19) && !in_slot(atoi(e + 19)));
    return e;
}

int kill(int pid, int sig)
{
    int (*real)(int, int) = dlsym(RTLD_NEXT, "kill");

    if (pid > 0 && !in_slot(pid)) {
        *__errno_location() = ESRCH;
        return -1;
    }
    return real(pid, sig);
}

