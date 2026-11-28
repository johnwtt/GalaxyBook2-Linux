/*
 * w737-tablet-mode - expose a SW_TABLET_MODE switch for the Samsung
 * Galaxy Book2 (W737) based on the last input device used.
 *
 * The W737 has a touchscreen but no hardware tablet-mode switch, so GNOME
 * never enters touch/tablet mode on its own.  This daemon creates a virtual
 * input device with SW_TABLET_MODE and toggles it:
 *
 *   finger touch              -> ON
 *   stylus                    -> no change (neither ON nor OFF)
 *   any keyboard key press    -> OFF
 *   any mouse motion          -> OFF
 *
 * While the stylus is in proximity, the touchscreen is grabbed with
 * EVIOCGRAB so palm/finger touches cannot reach libinput/GNOME.  It is
 * released when the stylus leaves proximity.
 *
 * The daemon reads the current key state with EVIOCGKEY when it starts so
 * that a pen already hovering over the screen is handled immediately, and
 * it retries a grab if the first attempt failed (e.g. EBUSY).
 *
 * GNOME (via libinput/mutter) listens to the switch and enables, among other
 * things, the automatic on-screen keyboard.
 *
 * Usage:
 *   w737-tablet-mode                 run the daemon
 *   w737-tablet-mode -v              run the daemon with verbose logging
 *   w737-tablet-mode on|off [secs]   force the switch for N seconds
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define UINPUT_NAME      "w737-tablet-switch"
#define IGNORE_PREFIX    "w737-"
#define MAX_DEVICES      64
#define RESCAN_SECONDS   2
#define POLL_TIMEOUT_MS  1000
#define GRAB_RETRY_MS    200
#define DEFAULT_SECONDS  5
#define PEN_RELEASE_DEBOUNCE_MS 150
#define KEY_BYTES        (KEY_CNT / 8)

struct device {
    int fd;
    char path[64];
    char name[128];
    bool touchscreen;
    bool pen;
    bool keyboard;
    bool mouse;
    bool tool_pen;
    bool tool_eraser;
    bool grabbed;
    bool grab_error_logged;
};

static struct device devices[MAX_DEVICES];
static size_t ndevices;

static int uifd = -1;
static int switch_state;
static bool verbose;
static bool pen_in_range;
static bool pen_release_pending;
static struct timespec pen_release_at;

static void
logmsg(const char *fmt, ...)
{
    char timestamp[32];
    time_t now = time(NULL);
    struct tm tm;
    va_list ap;

    localtime_r(&now, &tm);
    strftime(timestamp, sizeof(timestamp), "%H:%M:%S", &tm);

    fprintf(stderr, "%s w737-tablet-mode: ", timestamp);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static bool
bit_is_set(const uint8_t *bits, unsigned int bit)
{
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static void
emit_event(uint16_t type, uint16_t code, int32_t value)
{
    struct input_event ev = {
        .type = type,
        .code = code,
        .value = value,
    };

    if (uifd < 0)
        return;

    if (write(uifd, &ev, sizeof(ev)) < 0)
        logmsg("write uinput: %s", strerror(errno));
}

static void
set_switch(bool on)
{
    if (switch_state == on)
        return;

    switch_state = on;
    emit_event(EV_SW, SW_TABLET_MODE, on ? 1 : 0);
    emit_event(EV_SYN, SYN_REPORT, 0);
    logmsg("tablet mode %s", on ? "ON" : "OFF");
}

static void
set_touchscreen_grab(bool grab)
{
    for (size_t i = 0; i < ndevices; i++) {
        struct device *dev = &devices[i];

        if (!dev->touchscreen || dev->grabbed == grab)
            continue;

        if (ioctl(dev->fd, EVIOCGRAB, grab ? 1 : 0) < 0) {
            /* EBUSY can be transient; retry quietly from the main loop. */
            if (!dev->grab_error_logged) {
                logmsg("EVIOCGRAB %s on %s: %s",
                       grab ? "on" : "off", dev->path, strerror(errno));
                dev->grab_error_logged = true;
            }
            continue;
        }

        dev->grabbed = grab;
        dev->grab_error_logged = false;
        logmsg("%s %s (%s)", grab ? "touchscreen disabled" : "touchscreen enabled",
               dev->path, grab ? "stylus in proximity" : "stylus away");
    }
}

static bool
touchscreens_grabbed(void)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (devices[i].touchscreen && !devices[i].grabbed)
            return false;
    }
    return true;
}

static bool
any_pen_active(void)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (devices[i].tool_pen || devices[i].tool_eraser)
            return true;
    }
    return false;
}

static void
schedule_pen_release(void)
{
    clock_gettime(CLOCK_MONOTONIC, &pen_release_at);
    pen_release_at.tv_nsec += PEN_RELEASE_DEBOUNCE_MS * 1000000L;
    if (pen_release_at.tv_nsec >= 1000000000L) {
        pen_release_at.tv_sec++;
        pen_release_at.tv_nsec -= 1000000000L;
    }
}

static void
update_pen_proximity(void)
{
    bool active = any_pen_active();

    if (active) {
        /* Re-entry during the debounce window cancels a pending release. */
        pen_release_pending = false;

        if (!pen_in_range) {
            pen_in_range = true;
            logmsg("stylus in proximity");
            set_touchscreen_grab(true);
        }
    } else if (pen_in_range && !pen_release_pending) {
        pen_release_pending = true;
        schedule_pen_release();
    }
}

static void
poll_pen_release(void)
{
    struct timespec now;

    if (!pen_release_pending)
        return;

    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec < pen_release_at.tv_sec ||
        (now.tv_sec == pen_release_at.tv_sec &&
         now.tv_nsec < pen_release_at.tv_nsec))
        return;

    pen_release_pending = false;
    pen_in_range = false;
    logmsg("stylus out proximity");
    set_touchscreen_grab(false);
}

static int
pen_release_timeout_ms(void)
{
    struct timespec now;
    long ms;

    if (!pen_release_pending)
        return POLL_TIMEOUT_MS;

    clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (pen_release_at.tv_sec - now.tv_sec) * 1000L +
         (pen_release_at.tv_nsec - now.tv_nsec) / 1000000L;
    if (ms < 0)
        ms = 0;
    if (ms > POLL_TIMEOUT_MS)
        ms = POLL_TIMEOUT_MS;
    return (int)ms;
}

static int
poll_timeout_ms(void)
{
    int timeout = pen_release_timeout_ms();

    /* A grab may have failed transiently (EBUSY); keep retrying while the
     * pen is in range instead of waiting for the next proximity cycle. */
    if (pen_in_range && !touchscreens_grabbed() && timeout > GRAB_RETRY_MS)
        timeout = GRAB_RETRY_MS;

    return timeout;
}

static int
uinput_open(void)
{
    struct uinput_setup setup;
    int fd;

    fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        logmsg("open /dev/uinput: %s", strerror(errno));
        return -1;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_SW) < 0 ||
        ioctl(fd, UI_SET_SWBIT, SW_TABLET_MODE) < 0) {
        logmsg("uinput ioctl: %s", strerror(errno));
        close(fd);
        return -1;
    }

    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, sizeof(setup.name), "%s", UINPUT_NAME);
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x1d6b;   /* Linux Foundation */
    setup.id.product = 0x0104;
    setup.id.version = 0x0001;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0) {
        logmsg("uinput setup: %s", strerror(errno));
        close(fd);
        return -1;
    }

    if (ioctl(fd, UI_DEV_CREATE) < 0) {
        logmsg("UI_DEV_CREATE: %s", strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

static void
drop_device(size_t index)
{
    logmsg("device %s gone", devices[index].path);
    close(devices[index].fd);
    devices[index] = devices[--ndevices];
    update_pen_proximity();
}

static bool
device_known(const char *path)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (strcmp(devices[i].path, path) == 0)
            return true;
    }
    return false;
}

static void
scan_device(const char *path)
{
    uint8_t absbits[ABS_CNT / 8] = {0};
    uint8_t keybits[KEY_BYTES] = {0};
    uint8_t relbits[REL_CNT / 8] = {0};
    uint8_t propbits[INPUT_PROP_CNT / 8] = {0};
    uint8_t livekeys[KEY_BYTES] = {0};
    char name[128] = {0};
    struct device *dev;
    bool touchscreen = false, pen = false, keyboard = false, mouse = false;
    unsigned int qwerty = 0;
    int fd;

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;

    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
        close(fd);
        return;
    }
    name[sizeof(name) - 1] = '\0';

    /* Our own virtual switch, from either the daemon or the CLI. */
    if (strncmp(name, IGNORE_PREFIX, strlen(IGNORE_PREFIX)) == 0) {
        close(fd);
        return;
    }

    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits);
    ioctl(fd, EVIOCGPROP(sizeof(propbits)), propbits);

    /*
     * Keep the stylus and the touchscreen separate.  The stylus is the device
     * that advertises a pen tool; the touchscreen is the direct multitouch
     * panel.  Older W9013 descriptors can advertise a pen tool on the vendor
     * collection as well, which is why the check comes first.
     */
    pen = bit_is_set(keybits, BTN_TOOL_PEN) ||
          bit_is_set(keybits, BTN_TOOL_RUBBER);

    touchscreen = !pen &&
                  bit_is_set(propbits, INPUT_PROP_DIRECT) &&
                  bit_is_set(absbits, ABS_MT_POSITION_X) &&
                  bit_is_set(absbits, ABS_MT_POSITION_Y);

    if (!pen && !touchscreen) {
        if (bit_is_set(relbits, REL_X) && bit_is_set(relbits, REL_Y)) {
            mouse = true;
        } else {
            for (unsigned int code = KEY_Q; code <= KEY_P; code++)
                qwerty += bit_is_set(keybits, code) ? 1 : 0;
            keyboard = qwerty > 7;
        }
    }

    if (!pen && !touchscreen && !mouse && !keyboard) {
        close(fd);
        return;
    }

    if (ndevices >= MAX_DEVICES) {
        logmsg("too many input devices, ignoring %s", path);
        close(fd);
        return;
    }

    dev = &devices[ndevices++];
    dev->fd = fd;
    dev->touchscreen = touchscreen;
    dev->pen = pen;
    dev->keyboard = keyboard;
    dev->mouse = mouse;
    dev->tool_pen = false;
    dev->tool_eraser = false;
    dev->grabbed = false;
    dev->grab_error_logged = false;
    snprintf(dev->path, sizeof(dev->path), "%s", path);
    snprintf(dev->name, sizeof(dev->name), "%s", name);

    /*
     * The daemon may be (re)started while the pen is already hovering.  Key
     * state is not replayed by evdev, so fetch it once here.
     */
    if (pen && ioctl(fd, EVIOCGKEY(sizeof(livekeys)), livekeys) >= 0) {
        dev->tool_pen = bit_is_set(livekeys, BTN_TOOL_PEN);
        dev->tool_eraser = bit_is_set(livekeys, BTN_TOOL_RUBBER);
    }

    logmsg("device %s '%s' touchscreen=%d pen=%d kbd=%d mouse=%d",
           dev->path, dev->name, dev->touchscreen, dev->pen,
           dev->keyboard, dev->mouse);

    /* A touchscreen may appear after the stylus is already in proximity. */
    if (pen)
        update_pen_proximity();
    else if (touchscreen && pen_in_range)
        set_touchscreen_grab(true);
}

static void
scan_devices(void)
{
    DIR *dir;
    struct dirent *entry;

    for (size_t i = 0; i < ndevices; ) {
        if (access(devices[i].path, F_OK) < 0)
            drop_device(i);
        else
            i++;
    }

    dir = opendir("/dev/input");
    if (!dir)
        return;

    while ((entry = readdir(dir)) != NULL) {
        char path[64];

        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;

        snprintf(path, sizeof(path), "/dev/input/%.51s", entry->d_name);
        if (device_known(path))
            continue;

        scan_device(path);
    }

    closedir(dir);
}

static void
handle_event(struct device *dev, const struct input_event *ev)
{
    if (dev->pen) {
        if (ev->type != EV_KEY)
            return;

        if (ev->code == BTN_TOOL_PEN) {
            dev->tool_pen = ev->value;
            update_pen_proximity();
        } else if (ev->code == BTN_TOOL_RUBBER) {
            dev->tool_eraser = ev->value;
            update_pen_proximity();
        }

        /*
         * The stylus is neutral for tablet mode: it neither turns it ON nor
         * OFF.  Only a finger touch turns it ON; keyboard/mouse turn it OFF.
         * This keeps a visible on-screen keyboard from being dismissed just
         * because the pen entered proximity.
         */
        if (verbose && ev->value == 1 &&
            (ev->code == BTN_TOOL_PEN ||
             ev->code == BTN_TOOL_RUBBER ||
             ev->code == BTN_TOUCH))
            logmsg("stylus down on %s", dev->path);
    } else if (dev->touchscreen) {
        /* Ignore touch while the stylus is in proximity: the panel is grabbed
         * and must not drive the tablet-mode switch or leak palm touches. */
        if (pen_in_range)
            return;

        if (ev->type == EV_KEY && ev->value == 1 &&
            (ev->code == BTN_TOOL_FINGER ||
             ev->code == BTN_TOUCH)) {
            if (verbose && switch_state != 1)
                logmsg("finger touch down on %s", dev->path);
            set_switch(true);
        } else if (ev->type == EV_ABS &&
                   ev->code == ABS_MT_TRACKING_ID &&
                   ev->value >= 0) {
            if (verbose && switch_state != 1)
                logmsg("finger touch down on %s", dev->path);
            set_switch(true);
        }
    } else if (dev->keyboard) {
        if (ev->type == EV_KEY && ev->value == 1 && ev->code <= 0xff) {
            if (verbose && switch_state != 0)
                logmsg("key %u on %s", ev->code, dev->path);
            set_switch(false);
        }
    } else if (dev->mouse) {
        if (ev->type == EV_REL && ev->code <= REL_Y && ev->value != 0) {
            if (verbose && switch_state != 0)
                logmsg("pointer motion on %s", dev->path);
            set_switch(false);
        }
    }
}

static int
run_daemon(void)
{
    time_t last_scan;

    uifd = uinput_open();
    if (uifd < 0)
        return 1;

    scan_devices();
    if (ndevices == 0)
        logmsg("no input devices found");

    /* Boot up assuming tablet mode; the first keyboard/mouse event clears it. */
    set_switch(true);
    last_scan = time(NULL);

    for (;;) {
        struct pollfd fds[MAX_DEVICES + 1];
        int ret;
        int timeout;

        fds[0].fd = uifd;
        fds[0].events = 0;
        fds[0].revents = 0;

        for (size_t i = 0; i < ndevices; i++) {
            fds[i + 1].fd = devices[i].fd;
            fds[i + 1].events = POLLIN;
            fds[i + 1].revents = 0;
        }

        timeout = poll_timeout_ms();
        ret = poll(fds, ndevices + 1, timeout);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            logmsg("poll: %s", strerror(errno));
            return 1;
        }

        if (ret > 0) {
            for (size_t i = 0; i < ndevices; ) {
                struct input_event evs[64];
                ssize_t bytes;

                if (!(fds[i + 1].revents & (POLLIN | POLLERR | POLLHUP))) {
                    i++;
                    continue;
                }

                bytes = read(devices[i].fd, evs, sizeof(evs));
                if (bytes < 0) {
                    if (errno == EAGAIN || errno == EINTR) {
                        i++;
                        continue;
                    }
                    drop_device(i);
                    break;
                }
                if (bytes == 0) {
                    drop_device(i);
                    break;
                }

                for (size_t k = 0; k < (size_t)bytes / sizeof(evs[0]); k++)
                    handle_event(&devices[i], &evs[k]);

                i++;
            }
        }

        poll_pen_release();

        if (pen_in_range && !touchscreens_grabbed())
            set_touchscreen_grab(true);

        if (time(NULL) - last_scan >= RESCAN_SECONDS) {
            scan_devices();
            last_scan = time(NULL);
        }
    }
}

int
main(int argc, char **argv)
{
    bool on;
    unsigned int seconds = DEFAULT_SECONDS;

    if (argc <= 1)
        return run_daemon();

    if (strcmp(argv[1], "-v") == 0) {
        verbose = true;
        return run_daemon();
    }

    if (strcmp(argv[1], "on") == 0) {
        on = true;
    } else if (strcmp(argv[1], "off") == 0) {
        on = false;
    } else {
        fprintf(stderr, "usage: %s [-v | on|off [seconds]]\n", argv[0]);
        return 2;
    }

    if (argc > 2) {
        long value = strtol(argv[2], NULL, 10);
        if (value > 0)
            seconds = (unsigned int)value;
    }

    uifd = uinput_open();
    if (uifd < 0)
        return 1;

    /* Give udev/mutter a moment to notice the new switch device. */
    usleep(500000);

    set_switch(on);
    sleep(seconds);
    close(uifd);

    return 0;
}
