/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The board as an app built for Linux 6.12 finds it (see docs/emulation.md,
 * "Apps for Linux 6.12"). The panel, the touch strip and the board's switches
 * are the same parts as under the stock kernel, reached through the mainline
 * drivers' interfaces: the panel MCU on /dev/spidev0.1, the strip's touch
 * chip on /dev/spidev2.0 and the GPIO lines on /dev/gpiochip0 to 6. What the
 * deck does ends in the same panel[] and strip_at, and the lamps are read
 * from the same panel_spi. The device files themselves, /sys and the kernel's
 * release are set up by scripts/linux612.sh. Only the traffic is answered here.
 *
 * Included by djsdev.c.
 */

/* ---- The touch strip's chip, an AD7147 with one electrode per stage ---- */

#define STRIP_REGS 0x400
#define STRIP_STAGES 12
#define STRIP_REST 0x8000              /* an electrode's reading with no finger near */
#define STRIP_AMPLITUDE 4000           /* what a finger adds, over the two electrodes it covers */
#define STRIP_MARGIN 500               /* above rest by this: touched */
#define STRIP_PERIOD_US 10000          /* the chip converts all its stages about this often */

static unsigned short strip_regs[STRIP_REGS];
static int strip_seen = -1;            /* the finger, as of the last conversion read */
static long long strip_seen_us, strip_status_us;
static pthread_mutex_t strip_lock;

/* As the board leaves it: configured, converting, at rest. */
static void strip_reset(void)
{
    int i;

    strip_regs[0x00] = 0x0270;         /* power control: full power, eight stages */
    strip_regs[0x01] = 0x00FF;         /* calibration on those stages */
    strip_regs[0x07] = 0x0080;         /* an interrupt when the last one is converted */
    strip_regs[0x17] = 0x1471;         /* the chip's id */
    for (i = 0; i < STRIP_STAGES; i++) {
        unsigned short *stage = strip_regs + 0xE0 + 36 * i;

        strip_regs[0x0B + i] = STRIP_REST;
        stage[0x11] = STRIP_REST;                  /* ambient */
        stage[0x19] = STRIP_REST + STRIP_MARGIN;   /* highest, and the upper threshold */
        stage[0x1A] = STRIP_REST + STRIP_MARGIN;
        stage[0x20] = STRIP_REST - STRIP_MARGIN;   /* lowest, and the lower threshold */
        stage[0x21] = STRIP_REST - STRIP_MARGIN;
    }
}

/* The stages' readings for the finger where the deck has it. Position 0 to
 * 127, bottom to top, is centred on 6.29 down to 1.05 electrodes, and is
 * shared by the two electrodes around that point. */
static void strip_convert(void)
{
    int at = strip_at, i;
    unsigned centre, share;

    for (i = 0; i < 8; i++) {
        strip_regs[0x0B + i] = STRIP_REST;
    }
    strip_regs[0x09] = 0;
    strip_regs[0x0A] = 0x0080;
    strip_seen = at;
    if (at < 0) {
        return;
    }
    centre = 68813 + (0x7F - (at & 0x7F)) * 2706;  /* electrodes, in 1/65536 */
    share = ((centre & 0xFFFF) * STRIP_AMPLITUDE) >> 16;
    i = centre >> 16;
    strip_regs[0x0B + i] += STRIP_AMPLITUDE - share;
    strip_regs[0x0C + i] += share;
    for (i = 0; i < 8; i++) {
        if (strip_regs[0x0B + i] > STRIP_REST + STRIP_MARGIN) {
            strip_regs[0x09] |= 1u << i;
        }
    }
}

/* Under strip_lock. A reading starts at the status registers (0x08 on), which
 * lets go of the interrupt. The results that follow are that same conversion's,
 * so that a finger lifted between the two is not half seen. */
static unsigned strip_read(unsigned reg)
{
    if (reg >= 0x08 && reg < 0x0B + STRIP_STAGES) {
        long long now = now_us();

        if (reg == 0x08 || now - strip_seen_us > 2 * STRIP_PERIOD_US) {
            strip_convert();
            strip_seen_us = now;
        }
        if (reg < 0x0B) {
            strip_status_us = now;
        }
    }
    return strip_regs[reg];
}

static void strip_write(unsigned reg, unsigned value)
{
    if (reg < 0x08 || (reg >= 0x80 && reg < 0xE0)) {
        strip_regs[reg] = value;
    }
}

/* One byte each way. `at` counts the bytes since chip select went low: a
 * command word (11100, read, a 10-bit register), then the registers' words. */
static unsigned char strip_byte(unsigned at, unsigned char in)
{
    static unsigned command, reg, word;
    unsigned char out = 0;

    if (at < 2) {
        command = (command << 8 | in) & 0xFFFF;
        reg = command & 0x3FF;
        return 0;
    }
    if ((command >> 11) != 0x1C) {
        return 0;
    }
    if (command & 0x400) {
        if (!(at & 1)) {
            word = strip_read(reg);
        }
        out = at & 1 ? word & 0xFF : word >> 8;
    } else {
        word = (word << 8 | in) & 0xFFFF;
        if (at & 1) {
            strip_write(reg, word);
        }
    }
    if (at & 1) {
        reg = (reg + 1) & 0x3FF;
    }
    return out;
}

/* ---- /dev/spidevB.C: <linux/spi/spidev.h> ---- */

#define EMSGSIZE_ 90
#define EBUSY_ 16
#define SPIDEV_MAX 4096                /* the driver's bufsiz */
#define SPI_CS_WORD 0x1000
#define PANEL_TURN_US 1000             /* from an exchange to the panel MCU being ready for the next */

typedef struct {
    unsigned long long tx_buf, rx_buf;
    unsigned len, speed_hz;
    unsigned short delay_usecs;
    unsigned char bits_per_word, cs_change, tx_nbits, rx_nbits, word_delay_usecs, pad;
} SpiTransfer;

static Spi spidev_panel = {.name = "/dev/spidev0.1", .rx_bytes = SPI_FRAME};
static Spi spidev_strip = {.name = "/dev/spidev2.0"};
static volatile unsigned panel_turns;
static volatile long long panel_turn_us;

static int is_spidev(const Spi *s)
{
    return s == &spidev_panel || s == &spidev_strip;
}

static Spi *spidev_open(const char *path)
{
    static int reset;
    Spi *s = strcmp(path, spidev_panel.name) ? &spidev_strip : &spidev_panel;

    if (s == &spidev_panel) {
        panel_spi = s;
        slider_centre();
        return s;
    }
    pthread_mutex_lock(&strip_lock);
    if (!reset++) {
        strip_reset();
    }
    pthread_mutex_unlock(&strip_lock);
    return s;
}

/* SPI_IOC_MESSAGE(n). The bytes of a word longer than eight bits go out from
 * its high end, so in memory they are the other way round. */
static int spidev_message(Spi *s, const SpiTransfer *t, unsigned n)
{
    static pthread_mutex_t lock;
    unsigned char out[SPI_FRAME];
    unsigned i, k, total = 0, selected = 0;

    for (i = 0; i < n; i++) {
        unsigned bits = t[i].bits_per_word ? t[i].bits_per_word : s->bits_per_word ? s->bits_per_word : 8;
        unsigned bytes = bits > 16 ? 4 : bits > 8 ? 2 : 1;

        if (bits > 32 || (t[i].len & (bytes - 1))) {
            return midi_errno(EINVAL);
        }
        total += t[i].len;
        if (t[i].len > SPIDEV_MAX || total > SPIDEV_MAX) {
            return midi_errno(EMSGSIZE_);
        }
    }
    pthread_mutex_lock(s == &spidev_strip ? &strip_lock : &lock);
    if (s == &spidev_panel) {
        memset(out, 0, sizeof(out));
        spi_reply(s);
    }
    total = 0;
    for (i = 0; i < n; i++) {
        const unsigned char *tx = (const unsigned char *)(unsigned)t[i].tx_buf;
        unsigned char *rx = (unsigned char *)(unsigned)t[i].rx_buf;
        unsigned bits = t[i].bits_per_word ? t[i].bits_per_word : s->bits_per_word ? s->bits_per_word : 8;
        unsigned swap = bits > 16 ? 3 : bits > 8 ? 1 : 0;

        for (k = 0; k < t[i].len; k++, total++) {
            unsigned char in = tx ? tx[k ^ swap] : 0, reply = 0;

            if (s == &spidev_strip) {
                if ((s->mode & SPI_CS_WORD) && !(k & swap)) {
                    selected = 0;
                }
                reply = strip_byte(selected++, in);
            } else if (total < SPI_FRAME) {
                out[total] = in;
                reply = s->rx[total];
            }
            if (rx) {
                rx[k ^ swap] = reply;
            }
        }
        if (t[i].cs_change) {
            selected = 0;
        }
    }
    if (s == &spidev_panel) {
        if (total == SPI_FRAME) {
            spi_sent(s, out, total, "spidev");
            panel_turn_us = now_us();
            panel_turns++;
        } else {
            fprintf(stderr, "[djsdev] %s: a message of %u bytes, the panel takes %u\n", s->name, total, SPI_FRAME);
        }
    }
    pthread_mutex_unlock(s == &spidev_strip ? &strip_lock : &lock);
    if (s == &spidev_panel) {
        deck_start();
    }
    return total;
}

static int spidev_ioctl(Spi *s, unsigned long req, void *arg)
{
    unsigned nr = req & 0xFF, size = (req >> 16) & 0x3FFF;
    int get = (req >> 30) == 2;                    /* _IOR */

    if (((req >> 8) & 0xFF) != 'k') {
        return midi_errno(ENOTTY_);
    }
    switch (nr) {
    case 0:                                        /* SPI_IOC_MESSAGE */
        return size & (sizeof(SpiTransfer) - 1) ? midi_errno(EINVAL)
               : spidev_message(s, arg, size / (unsigned)sizeof(SpiTransfer));
    case 1:                                        /* MODE */
        if (get) {
            *(unsigned char *)arg = s->mode;
        } else {
            s->mode = (s->mode & ~0xFFu) | *(unsigned char *)arg;
        }
        return 0;
    case 2:                                        /* LSB_FIRST: this controller does not */
        if (get) {
            *(unsigned char *)arg = 0;
            return 0;
        }
        return *(unsigned char *)arg ? midi_errno(EINVAL) : 0;
    case 3:                                        /* BITS_PER_WORD */
        if (get) {
            *(unsigned char *)arg = s->bits_per_word ? s->bits_per_word : 8;
        } else if (*(unsigned char *)arg > 32) {
            return midi_errno(EINVAL);
        } else {
            s->bits_per_word = *(unsigned char *)arg;
        }
        return 0;
    case 4:                                        /* MAX_SPEED_HZ */
        if (get) {
            *(unsigned *)arg = s->speed;
        } else {
            s->speed = *(unsigned *)arg;
        }
        return 0;
    case 5:                                        /* MODE32 */
        if (get) {
            *(unsigned *)arg = s->mode;
        } else {
            s->mode = *(unsigned *)arg;
        }
        return 0;
    }
    return midi_errno(ENOTTY_);
}

/* ---- /dev/gpiochipN: the lines of <linux/gpio.h>, version 2 ---- */

#define GPIO_CHIPS 7
#define GPIO_LINES 32
#define GPIO_REQUESTS 16
#define GPIO_EDGE_POLL_US 500
enum { GPIO_USED = 1, GPIO_ACTIVE_LOW = 2, GPIO_INPUT = 4, GPIO_OUTPUT = 8, GPIO_RISING = 16, GPIO_FALLING = 32 };
enum { STRIP_CHIP = 3, STRIP_LINE = 28, PANEL_CHIP = 4, PANEL_LINE = 31 };

static const char *const GPIO_LABELS[GPIO_CHIPS] = {
    "209c000.gpio", "20a0000.gpio", "20a4000.gpio", "20a8000.gpio", "20ac000.gpio", "20b0000.gpio", "20b4000.gpio"
};

/* The lines the board names. `held`: the kernel keeps it. */
static const struct {
    unsigned char chip, line, high, held;
    const char *name;
} GPIO_NAMED[] = {
    {0, 5, 0, 0, "MIDI_PASS"},
    {4, 6, 0, 0, "LMT_xOFF_ON"},
#if DJSDEV_SP16
    {4, 5, 0, 0, "SEL_xDSF_THRU"},
#else
    {3, 31, 0, 0, "OUT2_MUTE"},
    {4, 5, 1, 0, "OUT2_SEL"},
    {4, 16, 1, 1, "BL_DIVON"},
#endif
};
#define GPIO_NAMES (sizeof(GPIO_NAMED) / sizeof(*GPIO_NAMED))

typedef struct { unsigned id, pad; unsigned long long value; } GpioAttr;
typedef struct { GpioAttr attr; unsigned long long mask; } GpioConfigAttr;
typedef struct {
    unsigned long long flags;
    unsigned num_attrs, pad[5];
    GpioConfigAttr attrs[10];
} GpioConfig;
typedef struct {
    unsigned offsets[64];
    char consumer[32];
    GpioConfig config;
    unsigned num_lines, event_buffer_size, pad[5];
    int fd;
} GpioRequest;
typedef struct {
    char name[32], consumer[32];
    unsigned offset, num_attrs;
    unsigned long long flags;
    GpioAttr attrs[10];
    unsigned pad[4];
} GpioInfo;
typedef struct { unsigned long long bits, mask; } GpioValues;
typedef struct {
    unsigned long long timestamp_ns;
    unsigned id, offset, seqno, line_seqno, pad[6];
} GpioEvent;

typedef struct {
    int used, fd, watched;
    unsigned chip, n;
    char consumer[32];
    unsigned char line[GPIO_LINES];
    unsigned flags[GPIO_LINES];
} GpioLines;

static const char GPIO_LINES_NAME[] = "GPIO lines";
static GpioLines gpio_lines[GPIO_REQUESTS];
static unsigned gpio_high[GPIO_CHIPS], gpio_is_output[GPIO_CHIPS];
static pthread_mutex_t gpio_lock;

/* Under gpio_lock, as all below that take a GpioLines. */
static void gpio_init(void)
{
    static int done;
    unsigned i;

    for (i = 0; !done && i < GPIO_NAMES; i++) {
        gpio_is_output[GPIO_NAMED[i].chip] |= 1u << GPIO_NAMED[i].line;
        gpio_high[GPIO_NAMED[i].chip] |= (unsigned)GPIO_NAMED[i].high << GPIO_NAMED[i].line;
    }
    done = 1;
}

/* A line's level, as a meter on the board would show it. The panel's ready
 * line changes level each time the MCU can take the next frame. The strip's
 * interrupt is low from the end of a conversion until its status is read. */
static int gpio_level(unsigned chip, unsigned line)
{
    if (chip == PANEL_CHIP && line == PANEL_LINE) {
        return (panel_turns - (panel_turns && now_us() - panel_turn_us < PANEL_TURN_US)) & 1;
    }
    if (chip == STRIP_CHIP && line == STRIP_LINE) {
        return now_us() - strip_status_us < STRIP_PERIOD_US;
    }
    return gpio_high[chip] >> line & 1;
}

static GpioLines *gpio_holder(unsigned chip, unsigned line, int *index)
{
    unsigned i, k;

    for (i = 0; i < GPIO_REQUESTS; i++) {
        for (k = 0; gpio_lines[i].used && gpio_lines[i].chip == chip && k < gpio_lines[i].n; k++) {
            if (gpio_lines[i].line[k] == line) {
                *index = k;
                return &gpio_lines[i];
            }
        }
    }
    return 0;
}

static int gpio_info(unsigned chip, GpioInfo *info)
{
    unsigned line = info->offset, i;
    GpioLines *holder;
    int index;

    if (line >= GPIO_LINES) {
        return midi_errno(EINVAL);
    }
    memset(info, 0, sizeof(*info));
    info->offset = line;
    info->flags = gpio_is_output[chip] >> line & 1 ? GPIO_OUTPUT : GPIO_INPUT;
    for (i = 0; i < GPIO_NAMES; i++) {
        if (GPIO_NAMED[i].chip == chip && GPIO_NAMED[i].line == line) {
            midi_text((unsigned char *)info->name, 32, GPIO_NAMED[i].name);
            if (GPIO_NAMED[i].held) {
                info->flags |= GPIO_USED;
                midi_text((unsigned char *)info->consumer, 32, GPIO_NAMED[i].name);
            }
        }
    }
    if ((holder = gpio_holder(chip, line, &index))) {
        info->flags = holder->flags[index] | GPIO_USED;
        memcpy(info->consumer, holder->consumer, 32);
    }
    return 0;
}

/* The flags and the output values of a request, or of a later SET_CONFIG. */
static int gpio_configure(GpioLines *l, const GpioConfig *c)
{
    unsigned flags[GPIO_LINES], high = 0, i, k;

    if (c->num_attrs > 10) {
        return midi_errno(EINVAL);
    }
    for (k = 0; k < l->n; k++) {
        flags[k] = c->flags;
        for (i = 0; i < c->num_attrs; i++) {
            if ((unsigned)c->attrs[i].mask >> k & 1) {
                if (c->attrs[i].attr.id == 1) {        /* FLAGS */
                    flags[k] = c->attrs[i].attr.value;
                } else if (c->attrs[i].attr.id == 2) { /* OUTPUT_VALUES */
                    high = (high & ~(1u << k)) | ((unsigned)c->attrs[i].attr.value & 1u << k);
                }
            }
        }
        if ((flags[k] & GPIO_INPUT && flags[k] & GPIO_OUTPUT) ||
            (flags[k] & (GPIO_RISING | GPIO_FALLING) && !(flags[k] & GPIO_INPUT))) {
            return midi_errno(EINVAL);
        }
    }
    for (k = 0; k < l->n; k++) {
        unsigned bit = 1u << l->line[k];

        l->flags[k] = flags[k];
        if (flags[k] & GPIO_INPUT) {
            gpio_is_output[l->chip] &= ~bit;
        } else if (flags[k] & GPIO_OUTPUT) {
            gpio_is_output[l->chip] |= bit;
            if ((high >> k & 1) ^ !!(flags[k] & GPIO_ACTIVE_LOW)) {
                gpio_high[l->chip] |= bit;
            } else {
                gpio_high[l->chip] &= ~bit;
            }
        }
    }
    return 0;
}

/* The edges of a request's lines: seen here by looking often, and sent as the
 * kernel's events to the other end of what the app reads. */
static void *gpio_edges(void *arg)
{
    GpioLines *l = arg;
    unsigned level = 0, seq = 0, line_seq[GPIO_LINES], k;
    int first = 1;

    memset(line_seq, 0, sizeof(line_seq));
    for (;; first = 0) {
        pthread_mutex_lock(&gpio_lock);
        if (!l->used) {
            l->watched = 0;
            pthread_mutex_unlock(&gpio_lock);
            return 0;
        }
        for (k = 0; k < l->n; k++) {
            unsigned now = gpio_level(l->chip, l->line[k]) ^ !!(l->flags[k] & GPIO_ACTIVE_LOW);

            if (now != (level >> k & 1)) {
                level ^= 1u << k;
                if (!first && l->flags[k] & (now ? GPIO_RISING : GPIO_FALLING)) {
                    GpioEvent e;

                    memset(&e, 0, sizeof(e));
                    e.timestamp_ns = now_us() * 1000;
                    e.id = now ? 1 : 2;
                    e.offset = l->line[k];
                    e.seqno = ++seq;
                    e.line_seqno = ++line_seq[k];
                    send(fake_peer[l->fd], &e, sizeof(e), MSG_DONTWAIT | MSG_NOSIGNAL);
                }
            }
        }
        pthread_mutex_unlock(&gpio_lock);
        usleep(GPIO_EDGE_POLL_US);
    }
}

/* GPIO_V2_GET_LINE_IOCTL: a descriptor of its own for the lines. */
static int gpio_request(unsigned chip, GpioRequest *r)
{
    GpioLines *l = 0;
    unsigned i, k, edges = 0;
    int index, sv[2];

    if (!r->num_lines || r->num_lines > GPIO_LINES) {
        return midi_errno(EINVAL);
    }
    for (i = 0; i < GPIO_REQUESTS && !l; i++) {
        if (!gpio_lines[i].used && !gpio_lines[i].watched) {
            l = &gpio_lines[i];
        }
    }
    if (!l) {
        return midi_errno(EBUSY_);
    }
    for (k = 0; k < r->num_lines; k++) {
        if (r->offsets[k] >= GPIO_LINES) {
            return midi_errno(EINVAL);
        }
        for (i = 0; i < GPIO_NAMES; i++) {
            if (GPIO_NAMED[i].held && GPIO_NAMED[i].chip == chip && GPIO_NAMED[i].line == r->offsets[k]) {
                return midi_errno(EBUSY_);
            }
        }
        if (gpio_holder(chip, r->offsets[k], &index)) {
            return midi_errno(EBUSY_);
        }
        l->line[k] = r->offsets[k];
    }
    l->chip = chip;
    l->n = r->num_lines;
    memcpy(l->consumer, r->consumer, 32);
    l->consumer[31] = 0;
    if (gpio_configure(l, &r->config) < 0) {
        return -1;
    }
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv) < 0) {
        return -1;
    }
    if (sv[0] >= MAX_FD) {
        close(sv[0]);
        close(sv[1]);
        return midi_errno(24 /* EMFILE */);
    }
    fake_name[sv[0]] = GPIO_LINES_NAME;
    fake_peer[sv[0]] = sv[1];
    fake_spi[sv[0]] = 0;
    l->fd = r->fd = sv[0];
    l->used = 1;
    for (k = 0; k < l->n; k++) {
        edges |= l->flags[k] & (GPIO_RISING | GPIO_FALLING);
    }
    if (edges) {
        pthread_t t;

        l->watched = !pthread_create(&t, 0, gpio_edges, l);
        if (l->watched) {
            pthread_detach(t);
        }
    }
    fprintf(stderr, "[djsdev] /dev/gpiochip%u: %u line(s) from %u for \"%s\"\n", chip, l->n, l->line[0], l->consumer);
    return 0;
}

/* GPIO_V2_LINE_GET_VALUES, SET_VALUES and SET_CONFIG on such a descriptor. */
static int gpio_lines_ioctl(int fd, unsigned nr, void *arg)
{
    GpioValues *v = arg;
    GpioLines *l = 0;
    unsigned i, k;

    for (i = 0; i < GPIO_REQUESTS; i++) {
        if (gpio_lines[i].used && gpio_lines[i].fd == fd) {
            l = &gpio_lines[i];
        }
    }
    if (!l) {
        return midi_errno(EINVAL);
    }
    if (nr == 0x0D) {
        return gpio_configure(l, arg);
    }
    if (nr != 0x0E && nr != 0x0F) {
        return midi_errno(ENOTTY_);
    }
    if (nr == 0x0E) {
        v->bits = 0;
    }
    for (k = 0; k < l->n; k++) {
        unsigned low = !!(l->flags[k] & GPIO_ACTIVE_LOW), bit = 1u << l->line[k];

        if (!((unsigned)v->mask >> k & 1)) {
            continue;
        }
        if (nr == 0x0E) {
            v->bits |= (gpio_level(l->chip, l->line[k]) ^ low) << k;
        } else if (!(l->flags[k] & GPIO_OUTPUT)) {
            return midi_errno(1 /* EPERM */);
        } else if (((unsigned)v->bits >> k & 1) ^ low) {
            gpio_high[l->chip] |= bit;
        } else {
            gpio_high[l->chip] &= ~bit;
        }
    }
    return 0;
}

static int gpio_ioctl(int fd, const char *dev, unsigned long req, void *arg)
{
    unsigned nr = req & 0xFF, chip;
    int result;

    if (((req >> 8) & 0xFF) != 0xB4) {
        return midi_errno(ENOTTY_);
    }
    pthread_mutex_lock(&gpio_lock);
    gpio_init();
    if (dev == GPIO_LINES_NAME) {
        result = gpio_lines_ioctl(fd, nr, arg);
        pthread_mutex_unlock(&gpio_lock);
        return result;
    }
    chip = dev[strlen(dev) - 1] - '0';
    switch (nr) {
    case 0x01: {                                   /* GPIO_GET_CHIPINFO */
        unsigned char *c = arg;

        midi_text(c, 32, strrchr(dev, '/') + 1);
        midi_text(c + 32, 32, GPIO_LABELS[chip]);
        *(unsigned *)(c + 64) = GPIO_LINES;
        result = 0;
        break;
    }
    case 0x05:                                     /* GPIO_V2_GET_LINEINFO */
        result = gpio_info(chip, arg);
        break;
    case 0x07:                                     /* GPIO_V2_GET_LINE */
        result = gpio_request(chip, arg);
        break;
    default:
        fprintf(stderr, "[djsdev] %s: ioctl 0x%lx not emulated\n", dev, req);
        result = midi_errno(EINVAL);
    }
    pthread_mutex_unlock(&gpio_lock);
    return result;
}

/* Before the descriptor of a request goes. */
static void gpio_close(int fd)
{
    unsigned i;

    pthread_mutex_lock(&gpio_lock);
    for (i = 0; i < GPIO_REQUESTS; i++) {
        if (gpio_lines[i].used && gpio_lines[i].fd == fd) {
            gpio_lines[i].used = 0;
        }
    }
    pthread_mutex_unlock(&gpio_lock);
}

/* ---- What run.sh cannot put in place itself ---- */

/* /proc/asound: the host's kernel may have none, and nothing can be mounted
 * where there is no folder. Its stand-in is an ordinary folder. */
#define ASOUND "/proc/asound"
#define ASOUND_STANDIN "/opt/djsemu/asound"

static const char *path612(const char *path, char *buffer, unsigned size)
{
    unsigned n = sizeof(ASOUND) - 1;

    if (!path || !k612() || strncmp(path, ASOUND, n) || (path[n] && path[n] != '/') ||
        strlen(path + n) + sizeof(ASOUND_STANDIN) > size) {
        return path;
    }
    memcpy(buffer, ASOUND_STANDIN, sizeof(ASOUND_STANDIN) - 1);
    memcpy(buffer + sizeof(ASOUND_STANDIN) - 1, path + n, strlen(path + n) + 1);
    return buffer;
}
