/* Host driver for doubletap.h. argv[1]: the folder with the stand-in libraries libapp_util.so
 * and xlibapp_util.so (same code; only the first may be patched). stdin, one command per line:
 *   patch           patch libapp_util's slots, print "patched <n>"
 *   allow 0|1       the double_tap setting
 *   open 0|1        Real View is open
 *   tap vst|vlv     a tap through each library: "<lib> <toggle>" or "<lib> dropped"
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "../doubletap.h"

typedef long (*member_fn)(void *self);
static int allowed = 1, open_now;
static void *self_seen;

/* DJI's toggles, here: say which one ran and with which object */
__attribute__((visibility("default"))) long _ZN10VstManager29triggerNormalVstToggleRequestEv(void *self) {
    self_seen = self;
    return 1;
}
__attribute__((visibility("default"))) long _ZN16VirtualLvManager32triggerVirtualToggleRequestByIMUEv(void *self) {
    self_seen = self;
    return 2;
}

static member_fn real_vst, real_vlv;
static long hook_vst(void *self) { return dt_passes(allowed, open_now) ? real_vst(self) : 0; }
static long hook_vlv(void *self) { return dt_passes(allowed, open_now) ? real_vlv(self) : 0; }

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char path[512];
    void *lib[2];
    const char *names[2] = { "libapp_util.so", "xlibapp_util.so" };
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", argv[1], names[i]);
        if (!(lib[i] = dlopen(path, RTLD_NOW))) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    }
    char line[64], what[8];
    int v;
    while (fgets(line, sizeof line, stdin)) {
        if (!strncmp(line, "patch", 5)) {
            dt_slot slots[] = {
                { DT_SYM_VST_TOGGLE, (void *)hook_vst, (void **)&real_vst },
                { DT_SYM_VLV_TOGGLE, (void *)hook_vlv, (void **)&real_vlv },
            };
            dt_patch p = { DT_APP_UTIL, slots, 2, 0 };
            dl_iterate_phdr(dt_patch_cb, &p);
            printf("patched %d\n", p.patched);
        } else if (sscanf(line, "allow %d", &v) == 1) {
            allowed = v;
        } else if (sscanf(line, "open %d", &v) == 1) {
            open_now = v;
        } else if (sscanf(line, "tap %7s", what) == 1) {
            for (int i = 0; i < 2; i++) {
                member_fn tap = (member_fn)dlsym(lib[i], !strcmp(what, "vst") ? "tap_vst" : "tap_vlv");
                self_seen = NULL;
                long r = tap(&allowed);
                printf("%s %s\n", names[i], r == 1 && self_seen == &allowed ? "vst" : r == 2 && self_seen == &allowed ? "vlv" : "dropped");
            }
        }
    }
    return 0;
}
