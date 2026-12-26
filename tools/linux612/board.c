/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * An app for Linux 6.12 that checks what the emulator gives such apps
 * (tools/test_linux612.py). It goes through the kernel's own headers and
 * prints a line for each check, then echoes what the deck does until the
 * stop button is pressed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fb.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <poll.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

static void check(const char *what, int ok)
{
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    fflush(stdout);
}

static int contains(const char *path, const char *text)
{
    char buf[512] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

    if (fd >= 0) {
        close(fd);
    }
    return n > 0 && strstr(buf, text);
}

static int panel, strip;

/* The panel's 128 bytes in wire order, whatever the word size. */
static int exchange(const unsigned char *out, unsigned char *in, unsigned bits)
{
    unsigned char tx[128], rx[128];
    unsigned swap = bits / 8 - 1, i;
    struct spi_ioc_transfer t = {.tx_buf = (unsigned long)tx, .rx_buf = (unsigned long)rx, .len = 128,
                                 .bits_per_word = bits, .speed_hz = 1000000};

    for (i = 0; i < 128; i++) {
        tx[i ^ swap] = out[i];
    }
    if (ioctl(panel, SPI_IOC_MESSAGE(1), &t) != 128) {
        return -1;
    }
    for (i = 0; i < 128; i++) {
        in[i] = rx[i ^ swap];
    }
    return 0;
}

static int strip_words(unsigned reg, unsigned short *words, unsigned n)
{
    unsigned short tx[16] = {0xE400 | reg}, rx[16];
    struct spi_ioc_transfer t = {.tx_buf = (unsigned long)tx, .rx_buf = (unsigned long)rx, .len = 2 * (n + 1),
                                 .bits_per_word = 16};

    if (ioctl(strip, SPI_IOC_MESSAGE(1), &t) != (int)t.len) {
        return -1;
    }
    memcpy(words, rx + 1, 2 * n);
    return 0;
}

/* Where a finger is by the readings' centroid, 0 (bottom) to 127, or -1. */
static int strip_position(int *stages)
{
    unsigned short r[11];
    long sum = 0, moment = 0;
    int i, touched = 0;

    if (strip_words(0x08, r, 11)) {
        return -2;
    }
    for (i = 0; i < 8; i++) {
        long v = labs((long)r[3 + i] - 0x8000);

        sum += v;
        moment += v * i;
        touched += r[1] >> i & 1;
    }
    *stages = touched;
    if (!touched) {
        return -1;
    }
    /* centre = 1.05 + 5.244 * (127 - p) / 127, see strip_convert() */
    return 127 - (int)((moment * 65536.0 / sum - 68813) / 2706 + 0.5);
}

static int chip_line(const char *name, unsigned long long flags, int high)
{
    char path[32];
    int c, i;

    for (c = 0; c < 7; c++) {
        int chip;

        snprintf(path, sizeof(path), "/dev/gpiochip%d", c);
        chip = open(path, O_RDWR | O_CLOEXEC);
        for (i = 0; i < 32; i++) {
            struct gpio_v2_line_info info = {.offset = i};

            if (!ioctl(chip, GPIO_V2_GET_LINEINFO_IOCTL, &info) && !strcmp(info.name, name)) {
                struct gpio_v2_line_request r = {.num_lines = 1, .offsets = {i}, .consumer = "check"};

                if (info.flags & GPIO_V2_LINE_FLAG_USED) {
                    close(chip);
                    return -2;
                }
                r.config.flags = flags;
                r.config.num_attrs = 1;
                r.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
                r.config.attrs[0].attr.values = high;
                r.config.attrs[0].mask = 1;
                i = ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &r);
                close(chip);
                return i ? -1 : r.fd;
            }
        }
        close(chip);
    }
    return -3;
}

static int line_at(int chip, unsigned offset, unsigned long long flags)
{
    char path[32];
    struct gpio_v2_line_request r = {.num_lines = 1, .offsets = {offset}, .consumer = "check", .config.flags = flags};
    int fd;

    snprintf(path, sizeof(path), "/dev/gpiochip%d", chip);
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &r)) {
        r.fd = -errno;
    }
    close(fd);
    return r.fd;
}

static int value(int fd)
{
    struct gpio_v2_line_values v = {.mask = 1};

    return ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) ? -1 : (int)(v.bits & 1);
}

static void system_checks(int argc, char **argv)
{
    struct utsname u;
    char path[PATH_MAX], cwd[PATH_MAX];
    struct stat st;
    DIR *d;

    uname(&u);
    check("uname", !strcmp(u.release, "6.12.120"));
    check("osrelease", contains("/proc/sys/kernel/osrelease", "6.12.120"));
    check("the environment", getenv("BOOTMENU_KERNEL") && !strcmp(getenv("BOOTMENU_KERNEL"), "6.12") &&
          !strcmp(getenv("BOOTMENU_STICK"), "/mnt/sp16") && !strcmp(getenv("HOME"), getenv("CHECK_HOME")) &&
          !strcmp(getenv("BOOTMENU_APP_ID"), "linux612-check") && !getenv("DISPLAY"));
    check("app.ini's env", getenv("CHECK_DIR") && !strcmp(getenv("CHECK_DIR"), getenv("BOOTMENU_APP_DIR")));
    check("app.ini's args", argc == 3 && !strcmp(argv[1], "one") && !strcmp(argv[2], "*"));
    check("the app's folder", getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, getenv("BOOTMENU_APP_DIR")));
    check("the app's data folder", !stat(getenv("HOME"), &st) && S_ISDIR(st.st_mode));
    check("a folder for its state", !access("/run", W_OK));
    check("no stock devices", open("/dev/subucom_spi0.1", O_RDWR) < 0 && open("/dev/gpiodrv", O_WRONLY) < 0);
    check("spidev in /sys", realpath("/sys/class/spidev/spidev2.0/device", path) &&
          strstr(path, "/2010000.spi/") && !strcmp(path + strlen(path) - 7, "/spi2.0"));
    check("its device tree name", contains("/sys/class/spidev/spidev2.0/device/of_node/name", "strip"));
    check("the backlight", contains("/sys/class/backlight/pwm-backlight/max_brightness", "5"));
    check("the network interfaces", contains("/sys/class/net/lo/address", "00:00"));
    check("the cards", contains("/proc/asound/cards", "SerialMIDI0") && !access("/proc/asound/ak4452audio", F_OK) &&
          !stat("/proc/asound/SerialMIDI0", &st));
    d = opendir("/proc/asound");
    check("the cards' folder", d != NULL);
    if (d) {
        closedir(d);
    }
}

static void midi_check(void)
{
    struct snd_ctl_card_info info = {0};
    int fd = open("/dev/snd/controlC31", O_RDWR | O_CLOEXEC);

    check("the MIDI card", !ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) && !strcmp((char *)info.id, "SerialMIDI0"));
    close(fd);
    fd = open("/dev/snd/midiC31D0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    check("the MIDI port", fd >= 0 && write(fd, "\x90\x3c\x40", 3) == 3);
    close(fd);
}

static void gpio_checks(int sp16)
{
    struct gpiochip_info chip = {0};
    struct gpio_v2_line_values v = {.mask = 1, .bits = 0};
    int fd = open("/dev/gpiochip4", O_RDWR | O_CLOEXEC), out;

    check("gpiochip4", !ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &chip) && chip.lines == 32 && !strcmp(chip.label, "20ac000.gpio"));
    close(fd);
    out = chip_line(sp16 ? "SEL_xDSF_THRU" : "OUT2_MUTE", GPIO_V2_LINE_FLAG_OUTPUT, 1);
    check("a named line", out >= 0 && value(out) == 1);
    check("a line set", !ioctl(out, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) && value(out) == 0);
    check("a line in use", sp16 ? line_at(4, 5, GPIO_V2_LINE_FLAG_INPUT) == -EBUSY : line_at(3, 31, GPIO_V2_LINE_FLAG_INPUT) == -EBUSY);
    close(out);
    out = chip_line(sp16 ? "SEL_xDSF_THRU" : "OUT2_MUTE", GPIO_V2_LINE_FLAG_OUTPUT, 0);
    check("a line let go", out >= 0);
    close(out);
    if (!sp16) {
        check("the backlight's line is the kernel's", chip_line("BL_DIVON", GPIO_V2_LINE_FLAG_OUTPUT, 1) == -2);
    }
}

static void panel_checks(void)
{
    unsigned char out[128] = {0}, a[128], b[128];
    unsigned mode = SPI_MODE_1, speed = 1000000, got = 0;
    unsigned char bits = 32;
    int ready = line_at(4, 31, GPIO_V2_LINE_FLAG_INPUT), before, i, turns = 0;
    int edges = line_at(3, 28, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_FALLING);
    struct gpio_v2_line_event e;
    struct pollfd p = {.fd = edges, .events = POLLIN};

    check("spidev's settings", !ioctl(panel, SPI_IOC_WR_MODE32, &mode) && !ioctl(panel, SPI_IOC_RD_MODE32, &got) &&
          got == mode && !ioctl(panel, SPI_IOC_WR_BITS_PER_WORD, &bits) && !ioctl(panel, SPI_IOC_WR_MAX_SPEED_HZ, &speed));
    out[4] = 0x5A;
    check("a panel frame in bytes", !exchange(out, a, 8));
    usleep(5000);
    check("the same in 32-bit words", !exchange(out, b, 32) && !memcmp(a, b, 100));
    i = strcmp(getenv("BOOTMENU_UNIT"), "sp16") ? 0x58 : 0x28;
    check("the tempo slider at its centre", a[i] | a[i + 1]);
    for (i = 0; i < 20; i++) {
        usleep(3000);
        before = value(ready);
        exchange(out, a, 16);
        usleep(3000);
        turns += value(ready) != before;
    }
    check("the ready line after each frame", turns == 20);
    close(ready);
    strip_position(&i);
    check("an edge of the strip's interrupt", poll(&p, 1, 500) == 1 && read(edges, &e, sizeof(e)) == sizeof(e) &&
          e.id == GPIO_V2_LINE_EVENT_FALLING_EDGE && e.offset == 28);
    close(edges);
}

static void frame_buffer_check(void)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    unsigned char *map = MAP_FAILED;
    unsigned x, y;

    if (!ioctl(fd, FBIOGET_VSCREENINFO, &v) && !ioctl(fd, FBIOGET_FSCREENINFO, &f)) {
        map = mmap(0, f.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    check("the frame buffer", map != MAP_FAILED);
    if (map != MAP_FAILED) {
        for (y = 0; y < v.yres; y++) {
            for (x = 0; x < f.line_length; x++) {
                map[y * f.line_length + x] = 0xFF;
            }
        }
    }
}

int main(int argc, char **argv)
{
    int sp16 = !strcmp(getenv("BOOTMENU_UNIT"), "sp16"), last = -1, at, stages, stop;
    unsigned char out[128] = {0}, in[128];
    unsigned short id = 0;

    system_checks(argc, argv);
    panel = open("/dev/spidev0.1", O_RDWR | O_CLOEXEC);
    strip = open("/dev/spidev2.0", O_RDWR | O_CLOEXEC);
    check("the SPI devices", panel >= 0 && strip >= 0);
    check("the strip's chip", !strip_words(0x17, &id, 1) && id == 0x1471);
    gpio_checks(sp16);
    panel_checks();
    midi_check();
    frame_buffer_check();
    out[8] = 0xA5;
    puts("ready");
    fflush(stdout);
    do {
        usleep(4000);
        if (exchange(out, in, 32)) {
            return 1;
        }
        at = strip_position(&stages);
        if (at != last) {
            printf("strip %d %d\n", at, stages);
            fflush(stdout);
            last = at;
        }
        stop = in[2] >> 2 & 1;
    } while (!stop);
    puts("stopped");
    return 0;
}
