/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The sound input as an app for Linux 6.12 may read it: without waiting,
 * until none is left (tools/test_linux612.py). A soft-float program, with
 * its own C library and the unit's libasound. It also checks that the app
 * may put its own loader in /lib, and that a program without large file
 * support can list a folder.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* alsa-lib's, whose headers are not needed for these few. */
int snd_pcm_open(void **pcm, const char *name, int stream, int mode);
int snd_pcm_set_params(void *pcm, int format, int access, unsigned channels, unsigned rate, int resample, unsigned us);
int snd_pcm_wait(void *pcm, int timeout);
long snd_pcm_readi(void *pcm, void *buffer, unsigned long frames);
int snd_pcm_close(void *pcm);

enum { CAPTURE = 1, NONBLOCK = 1, S24_LE = 6, INTERLEAVED = 3 };

static void check(const char *what, int ok)
{
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    fflush(stdout);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int listed(const char *folder, const char *name)
{
    DIR *d = opendir(folder);
    struct dirent *e;
    int found = 0;

    while (d && (e = readdir(d))) {
        found |= !strcmp(e->d_name, name);
    }
    if (d) {
        closedir(d);
    }
    return found;
}

int main(void)
{
    static int frames[64 * 2];
    char line[256] = "";
    void *pcm;
    double start;
    long n, total = 0;
    int empty = 0, opened;
    FILE *f = fopen("/proc/asound/cards", "r");

    check("the cards through stdio", f && fgets(line, sizeof(line), f) && strstr(line, "ak4452audio"));
    if (f) {
        fclose(f);
    }
    check("a folder's files", listed(".", "app.ini") && listed("/sys/class/backlight", "pwm-backlight"));
    check("an own loader in /lib", !unlink("/lib/ld-linux.so.3") && !symlink("/tmp/none", "/lib/ld-linux.so.3"));
    opened = !snd_pcm_open(&pcm, "hw:ak4452audio,0", CAPTURE, NONBLOCK) &&
             !snd_pcm_set_params(pcm, S24_LE, INTERLEAVED, 2, 44100, 0, 5000);
    check("the input opens", opened);
    if (!opened) {
        return 0;
    }
    start = now();
    while (now() < start + 2) {
        while ((n = snd_pcm_readi(pcm, frames, 64)) > 0 && now() < start + 2) {
            total += n;
        }
        if (n != -EAGAIN) {
            break;
        }
        empty++;
        snd_pcm_wait(pcm, 100);
    }
    check("the input runs empty", empty > 100);
    check("the input's rate", total > 2 * 44100 * 0.9 && total < 2 * 44100 * 1.1);
    snd_pcm_close(pcm);
    return 0;
}
