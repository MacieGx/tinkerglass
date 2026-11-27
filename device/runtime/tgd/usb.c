/*
 * The tinkerglass USB mode.
 *
 * Adds tinkerglass' own interfaces next to DJI's unchanged ones:
 *   0 control 0  (usually the web app or tg)
 *   1 control 1  (usually the PC app)
 *   2 mass storage, 3-7 DJI bulk, 8 ADB  (as in DJI's own mode)
 *   9 video
 * The two control interfaces are identical: same protocol, same data. RNDIS is
 * left out to fit the controller's 11 IN / 11 OUT endpoints. boot.rc holds the
 * init side: dji.tinkerglass.usb=1 creates and mounts the functions and starts
 * tg-usbd (it holds their ep0); sys.usb.config=tinkerglass links and binds
 * them; its none action removes our links again, so DJI's own modes (the DUML
 * ADB enable) come back clean. ADB is part of the mode, so after a boot start
 * the goggles need no DUML enable.
 *
 * On by default; `tgd usb off` turns it off from the next boot (state file
 * usb_mode = "off"). Runs only in a boot session, after every boot gate (kill
 * switch, firmware build, the BACK bypass, the attempt ladder), in a detached
 * child so the UI start never waits. Safety: the mode is only entered once
 * tg-usbd's endpoints exist, and if it does not bind, the previous mode comes
 * back.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tgd.h"

#define GADGET_UDC "/sys/kernel/config/usb_gadget/g1/UDC"
#define PROP_MAX 92   /* PROP_VALUE_MAX */
#define FFS_DIR "/dev/usb-ffs/"
static const char *const EPS[] = {
    FFS_DIR TG_USB_FUNCTIONS_CONTROL0 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_CONTROL1 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_VIDEO "/ep2",
};

static void setting_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_STATE, TG_FILE_USB_MODE); }

int usb_mode_enabled(void) {
    char p[TGC_PATH_MAX], v[16] = "";
    setting_path(p, sizeof p);
    if (tgc_read(p, v, sizeof v) < 0) return 1;
    return strncmp(v, "off", 3) != 0;
}

static int eps_ready(void) {
    for (size_t i = 0; i < sizeof EPS / sizeof EPS[0]; i++)
        if (!tgc_exists(EPS[i])) return 0;
    return 1;
}

int usb_mode_active(void) {
    char udc[64] = "", state[PROP_MAX] = "";
    plat_prop_get("sys.usb.state", state, sizeof state);
    if (strcmp(state, TG_USB_CONFIG_MODE)) return 0;
    /* the ADB shell may not read configfs under enforcing: then the state alone */
    if (tgc_read(GADGET_UDC, udc, sizeof udc) < 0) return 1;
    return udc[0] && udc[0] != '\n';
}

static void enter(void) {
    char was[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", was, sizeof was);
    if (!strcmp(was, TG_USB_CONFIG_MODE)) return;
    if (plat_prop_set("dji.tinkerglass.usb", "1") < 0) {
        tgc_log('W', "usb", "cannot request the functions; USB stays %s", was);
        return;
    }
    int64_t t0 = tgc_mono_ms();
    while (!eps_ready() && tgc_mono_ms() - t0 < 5000) tgc_sleep_ms(100);
    if (!eps_ready()) {
        tgc_log('W', "usb", "tg-usbd not ready after 5 s; USB stays %s", was);
        return;
    }
    tgc_log('I', "usb", "functions ready after %ld ms; switching USB %s -> %s", (long)(tgc_mono_ms() - t0), was, TG_USB_CONFIG_MODE);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", TG_USB_CONFIG_MODE);
    t0 = tgc_mono_ms();
    while (!usb_mode_active() && tgc_mono_ms() - t0 < 8000) tgc_sleep_ms(200);
    if (usb_mode_active()) {
        tgc_log('I', "usb", "USB mode bound after %ld ms", (long)(tgc_mono_ms() - t0));
        return;
    }
    tgc_log('W', "usb", "USB mode did not bind; back to %s", was);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", was[0] ? was : TG_USB_CONFIG_STOCK);
}

void usb_mode_start(void) {
    if (!usb_mode_enabled()) {
        tgc_log('I', "usb", "USB mode off (tgd usb on); USB stays as DJI set it");
        return;
    }
    pid_t c = fork();
    if (c < 0) { tgc_log('W', "usb", "fork: cannot switch USB"); return; }
    if (c > 0) { waitpid(c, NULL, 0); return; }
    /* child: detach once more so the supervisor never has to reap it */
    if (fork() != 0) _exit(0);
    /* it may run for ~15 s: hold none of the session's files, above all not its lock (flock
     * locks are shared across fork), or the next start in that time finds a session running */
    for (int fd = 3; fd < 1024; fd++) close(fd);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); if (null > 2) close(null); }
    enter();
    _exit(0);
}

/* tgd usb [on|off]: the setting takes effect at the next boot start */
int cmd_usb(const char *arg) {
    char p[TGC_PATH_MAX];
    setting_path(p, sizeof p);
    if (arg && !strcmp(arg, "off")) {
        if (tgc_write_atomic(p, "off\n", 4, 0644) < 0) return tgd_fail("cannot write %s", p);
        tgc_log('I', "usb", "USB mode off from the next boot");
    } else if (arg && !strcmp(arg, "on")) {
        if (unlink(p) < 0 && tgc_exists(p)) return tgd_fail("cannot remove %s", p);
        tgc_log('I', "usb", "USB mode on from the next boot");
    } else if (arg) {
        return tgd_fail("usage: tgd usb [on|off]");
    }
    char cfg[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", cfg, sizeof cfg);
    printf("{\"ok\":true,\"enabled\":%s,\"active\":%s,\"config\":\"%s\"}\n",
           usb_mode_enabled() ? "true" : "false", usb_mode_active() ? "true" : "false", cfg);
    return 0;
}
