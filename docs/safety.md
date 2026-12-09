# Safety

The goggles have no recovery partition and no known way to reflash them. "Bricked" means they no
longer boot. The known ways to get there: writing `/system` (dm-verity with
`restart_on_corruption`), corrupting a boot-critical file on `/vendor` (SELinux policy, init `.rc`,
libraries loaded at boot), raw partition writes, or touching the boot slot or bootloader.
Everything below is designed around avoiding those, and around always getting back to the stock
menu.

## Invariants

| # | Invariant | Enforced by |
|---|---|---|
| I1 | We write only `/vendor/tinkerglass/**` (including the fixed `boot.rc`), `/data/tinkerglass/**` (and the removal of `/data/vendor/tinkerglass/**`, where versions up to 0.3.0 kept it), and exactly the two boot-trigger files in `/cache/upgrade_test/`. No stock file is changed, so there is nothing to back up or restore. | `tgd commit` writes only below the version dir plus `boot.rc`; index paths are validated; `boot.c` writes only the trigger pair; tests |
| I2 | No code of ours runs in `init`, `dji_sys`, `dji_network`, `adbd`, `dji_upgrade`. | the loader does nothing outside `dji_glasses`; only `tgd` sets `LD_PRELOAD`, only for `dji_glasses`; apps get none; `core.display`'s `read`/`ioctl` interposers are inactive in any process where it was not initialised (`dji_glasses`' children may inherit `LD_PRELOAD`); the boot trigger is one fixed command line that runs in `start_dji_system`'s domain and only calls `setprop` |
| I3 | Every failure of our code ends with the stock `dji_glasses` running. | `tgd` supervisor; tests |
| I4 | Missing or unreadable state means "not armed" / "paused". | `tgd boot`; tests |
| I5 | Only commit, cleanup (`finalize`/`settle`), rollback (`rollback`/`revert`) and uninstall remount `/vendor` read-write. They check the read-only remount on exit. | `vendor_ro()`; tests |
| I6 | State files are written atomically (tmp, fsync, rename, fsync dir). | `tgc_write_atomic` |
| I7 | Bounded flash writes: ring log of 2 × 256 KiB, rate-limited; no per-frame files. | `tgc_log` |
| I8 | One kernel-memory write per boot, only after every boot gate of `tgd boot` has passed (kill switch, boot mode, firmware build unchanged since install, BACK bypass, attempt ladder): it clears the enforce byte of `selinux_state` through `/dev/mem`, only at a firmware-matrix address whose word has the expected signature. A bypassed or skipped boot writes nothing. A failed switch (no address matches, `/dev/mem` not openable or mappable) starts no session, keeps the stock UI and counts as a failed start, so the attempt ladder pauses boot start after repeated failures (`last_boot`: "skipped: SELinux switch failed"). A host switches a stock-booted unit the same way (busybox `devmem`) once, when its ADB connection opens, independent of those gates (a BACK-bypassed unit is switched when a host connects); a reboot resets it. Where no address matches, the host writes nothing and refuses what needs permissive; the kill switch (`never`, a state file) is still tried (host-tested only). | `tgd` `selinux.c`, called once in `session.c` after the gates; addresses from `contract/firmware.json`; tests |
| I9 | Every directory has the mode and label the contract gives it (`contract/device.json` `tree`), however it was created first. tgd creates and repairs them at commit and at every start, with umask 022; host code creates only the upload stage (with the same mode). Symlinks in the tree are refused, never followed. | `device/runtime/tgd/tree.c`; tests |
| I11 | The USB mode changes the gadget only through init (`boot.rc` actions on `dji.tinkerglass.usb` and `sys.usb.config`), only in a boot session after every boot gate (BACK bypass included), and only once `tg-usbd`'s endpoints exist; if it does not bind, the previous mode comes back. DJI's functions are linked unchanged and never opened (no `ep0` of theirs, no `bulk4` access); our extra `none` action removes our links, so DJI's own modes come back clean. | `tgd` `usb.c`, `boot.rc`, `tg dev build`'s check of `boot.rc` against the contract; validated on hardware |
| I10 | The MCU head-attitude stream is switched only by the hub's IMU helper and stopper, with only the two fixed payloads, and every way the stream ends sends the stop (a forgotten stop writes a router error per packet into `/blackbox`: unbounded flash writes). | `core.hub` (`mcu.h` has no other command; the helper stops on unsubscribe, hub exit and hub death; the hub's stopper after a helper death; the `run/hub/imu_on` marker checked at every hub start and by `tgd` at the end of a session); tests |
| I12 | The O4 radio is changed only in its RAM, only by the `analog` mod's service, and only where the radio's firmware has the expected words. The program added there has no command to transmit. Every way out of analog, a crash of the picture and a killed service included, restarts the radio with DJI's firmware; a power cycle does too. | `mods/analog/view/service.c`, `load.c`, `hook/hook.c`; `mods/analog/test/service.test.ts` |

## Analog recording and flash writes

A successful stock Record action changes a request in the session's run
directory. A UI that restarts while DJI's recorder runs leaves the request as it is. The viewer copies complete fields into a bounded RAM queue, not per-field files on internal storage.
Only the writer thread touches the card during a take. It opens the existing media directory on FAT/exFAT, keeps its
directory descriptor across writes and never opens a DJI movie for writing. The only directories it creates are
`TINKERGLASS/ANALOG` and its parent at the card's root, after checking that the root is FAT/exFAT; nothing inside
`DCIM`. Own takes and unpaired fields go there, with names that are not DCF-shaped. It creates its files
exclusively. If the filesystem cannot rename without replacing an existing file, the fields keep their standalone
name. An existing sidecar of DJI's clip is not changed.

The writer checks for 2 GiB of free space before creating a file and again at the two-second data-sync interval.
An I/O error ends the take; short final fields can be discarded during export. The sync interval is not a bound
on data loss after power failure. If a DJI clip does not appear within ten seconds or its size stops changing for
three seconds, the fields recording ends without asking DJI to stop.

With `recording` set to `H.264 full rate` or `Raw full rate`, no DJI movie is expected: the Record button requests
raw fields without starting DJI's DVR. The writer acknowledges the request after the first field and holds its lock
until the take has drained; a button press cannot switch to the DVR during that drain. On FAT32 a take goes on
under the next number before its file reaches 4 GiB (`analog_rec_part_mb`).

**Conversion after the take.** A separate process (`analog_view convert`, started by the analog preload) turns
the takes whose sidecar says `convert=1` into MP4s, one at a time, with DJI's OMX AVC encoder. The card is its
queue: no queue file is written to internal storage. It runs only while nothing records (DJI's DVR idle, no take of
ours, draining included), no O4 aircraft is armed and the card folder is there; every Record press tells it to stop
before DJI's handler runs, and it is killed if it has not left within two seconds. Its socket to the UI closing
ends it, so it never outlives the session. It writes `TAKE-nnnn.MP4.part`, syncs it, reads it back with its cached
pages dropped and checks it box by box (one key-first fragment after another, the number of pictures and their
total duration against the fields) before the rename to `.MP4`, then appends `video=` and `converted=` to the
sidecar and syncs it. Only then, with `keep_raw` off (the default), are the raw fields deleted; that check is the
only guard before a deletion. A try is written to the sidecar
before the encoder opens; a failure, a crash or a hang counts against the take and after three it is left alone,
while a try cut after it had published part of the MP4 (a power-off) does not. A converter that says nothing for
15 s is killed, and three runs in a row that end abnormally hold it until the next take, so a failing encoder
cannot fill internal storage with crash dumps. Flash writes on internal storage: the converter's lock file once per
start, and its lines in `service.log`, which it cuts at `log_bytes` when the analog service is not there to do so.

## Recovery ladder

| Level | Trigger | Needs | Result |
|---|---|---|---|
| 1 | `dji_glasses` crashes | nothing | restarted; 3 crashes in 120 s → stock menu |
| 2 | the start never becomes healthy (35 s) | nothing | stock menu; the log names the suspected module |
| 3 | 2 boots in a row that never became healthy: not healthy, a crash loop, a hang, or anything that ends the boot within the 35 s before the health check (a power cut, a switch-off, a kernel panic); a stop, reboot, power-off or update from a host never counts | nothing | boot start pauses until re-armed |
| 4 | tap BACK repeatedly from power-on until about 25 s in (the stock menu shows from ~10 s, `tgd boot` looks for BACK at ~17–20 s; under enforcing it sees key events, not a held key, since the policy blocks `EVIOCGKEY` and the keys have no autorepeat) | the goggles | stock menu for this boot |
| 5 | the app: Stop, start at power-on off, Uninstall; `tg boot never` (the kill switch: no start at all, also refused from the host, until `tg boot on` or `off`) | PC/phone + USB | stock menu |

**Health** = 35 s after start, the `dji_glasses` that `tgd` started is still running and the loader
reports that every expected module initialised. Frames pushed by the UI are logged but not
required: with the screens off (presence sensor) the UI may not render. A boot session counts
as a boot attempt until it is healthy or a host stops, reboots, switches off or updates it. After
the health check, everything `tgd` sees falls back by itself; what ends a boot with none of our
code left to notice (a panic, a hang, a power cut) no longer moves the ladder. Such a failure
(see Known gaps) would loop without pausing boot start, but each boot runs long enough to turn
tinkerglass off on the goggles (the settings menu), from the app, or with BACK at power-on.

**Suspect** = the module whose `tg_mod_init` was running when the process died (breadcrumb), else
the library that contains the crash address (best effort, recorded by the loader's signal
handler).

## Boot start (opt-in)

On fw 01.00.1600 init reads no rc from writable storage: it parses `/init.rc`,
`/init.environ.rc`, `/init.devtmpfs.rc` and `/system/etc/init` only. It does run a caller-controlled command line, though: `product_debug_config` runs
`start_upgrade_test.sh -r` on every boot, `upgrade_test load_cmd` reads
`/cache/upgrade_test/upgrade_info` and `UP_INFO_BLK_UP_TEST_SAVED_CMD`, deletes both and runs the
string as root in `u:r:start_dji_system:s0`. `tgd` plants exactly one fixed command there,
compiled into the binary and never read from a file:

```
/system/bin/setprop ctl.loadrc /vendor/tinkerglass/boot.rc; /system/bin/setprop dji.tinkerglass.boot 1; : upgrade_test
```

`ctl.loadrc` makes init parse `/vendor/tinkerglass/boot.rc` in RAM (synchronously, in the
property-service thread; a runtime-loaded `on property:` action matches later property changes),
and `dji.tinkerglass.boot=1` starts `tinkerglass_boot`. `tgd` is labeled `dji_services_exec`, so init's
existing transition runs it in `u:r:dji_services:s0`. Every failure (missing or mismatched
trigger files, missing rc, mislabeled binary) ends with init doing nothing: the stock UI runs.

`tgd boot` leaves the stock UI alone unless: armed, kill switch off, `bootmode` 0 (a charger boot
is not ours), `/data/dji/amt/state` not an aging mode, firmware build unchanged since the
install, BACK not held, fewer than 2 failed starts, and then the switch to permissive SELinux
succeeds (I8; after a failed one the next boot tries again). Every early exit decides what the
*next* boot finds, because the boot that used the trigger consumed it: retry after a bypass or an early
error; nothing after disarm, the kill switch, a firmware change or the attempt ladder.
If boot cannot take the install lock immediately, it leaves stock running for that boot. It
does not wait past the BACK window or race an uninstall to replant the trigger. Unless the
installer re-arms it, the consumed trigger stays absent until a host restores boot start.

The two files are derived state: `/cache` is wiped by the stock clean-log path, by factory/aging
scripts, by `fs_mgr` on a mount failure and possibly by an OTA. `tgd boot` plants them before it
touches the UI (so a crash during the start retries once), a manual `tgd start` repairs a wiped
`/cache` while armed, and `tg boot off`, `tg uninstall` and a commit without a `boot_rc` all remove
them. The kill switch keeps an armed trigger: the next boot still runs it and starts `tgd boot`,
which exits before touching the UI and plants nothing (the stock reader already consumed the
files), so the boot after that is plain stock. That lets the first boot on new hardware prove the
handoff without taking over the stock UI.

`tg boot never` is that kill switch (`tgd safe on`, after stopping a running session); `tg boot
on` and `tg boot off` end it, in an order where no step in between
allows more than the end state: `off` disarms (removing the trigger) before the kill switch goes;
`on` lifts it only right before arming (tgd refuses to arm while it is on) and puts it back if
arming fails. tgd itself is unchanged: `arm`, `disarm` and `safe on|off` are its commands.

The same tag carries DJI's own saved command (upgrade_test's resume after a reboot). When the
stock reader would run a command that is not ours on the next boot (the tag names a size, the
block holds that many bytes with the marker, and it is not our payload), `tgd` neither overwrites
nor removes it: `tgd arm` refuses ("power-cycle once"), a session start skips the plant and logs
it, and that boot belongs to DJI. A missing or damaged pair runs nothing and is simply replaced.

Known gaps: an interrupted charger boot can lose the trigger. Switched off on USB, the unit
boots into charger mode, where the stock reader consumes the trigger at ~5 s and `tgd boot`
plants it again milliseconds later; powering on within that window leaves the next boots stock
until a host session (`tg arm`, `tg start`) plants it again. Safe, but boot start silently
stops. Also: the unit once panicked (`hung_task`, the only panic in more than a hundred recorded
boots) about two minutes after an install had restarted the UI twice within two seconds: DJI
daemons hung in `optee_open_session` from 10 s after a stock `dji_glasses` was SIGKILLed 1.5 s
into its start. Not reproduced, cause not proven. A panic that late in a boot does not pause
boot start (see Health). `tgd` never stops a `dji_glasses` (stock or ours) that started less than
15 s ago (`ui_settle_s`): it waits, except on an orderly power-off. In-process mods need the
restart: `LD_PRELOAD` is read only at exec, and the trigger runs ~11 s after the stock UI started. If `tgd` itself dies after stopping
the stock UI, nothing restarts the stock UI for that boot (the counter catches it on later
boots when it happens before the health check; later, it is a failure none of our code is left to
notice, see Health); stop sessions with `tgd stop`, never `setprop ctl.stop tinkerglass` (init kills the whole
process group and the UI stays down until a restart). An rc failure can't loop the unit: the
services are not `critical`, syntax errors are skipped, a missing or mislabeled `tgd` is simply
not started. The one write that could stop a boot is damage to `/vendor` during an rw window
(first-stage init loads the SELinux policy from `/vendor/etc/selinux`), which is why rw windows
stay short and verified.

## Validated vs. not yet validated

Hardware results are on fw 01.00.1600. `contract/firmware.json` also lists 01.00.0900 and
01.00.1500 as untested: the ADB and SELinux values (one set for every firmware) are reported
working there; nothing of tinkerglass is validated on them and boot start is off.

| Item | Status |
|---|---|
| tgd install transaction, boot decisions, supervisor, fallback, RAM installs, directory tree | host tests (`device/runtime/tgd/test`, `host/core/test`) |
| TS planner ↔ C index parser | host test |
| Schema 3 platform / firmware compatibility gate | host-tested, including rejection before device operations; uses the build's fixed platform target, not device detection; **not yet validated** on hardware |
| ADB enable over DUML (`tg adb`) | **validated on hardware** |
| SELinux mode detection and the host's permissive switch (busybox `devmem`) | **validated on hardware** (while enforcing, reading the mode is denied: that denial is what "enforcing" looks like) |
| `tgd boot`'s permissive switch (I8) | **validated on hardware** (a normal boot switches before the modded UI; a charger boot and a BACK-bypassed boot write nothing and stay enforcing); host-tested against a fake `/dev/mem` |
| RAM install: tgd mounts the tmpfs, labels on tmpfs files, empty mount point created once | **validated on hardware** |
| Development-site update tried over an existing install | host-tested for RAM target, boot state and no `/vendor` remount; restored install after reboot and web UI **not yet validated** on hardware |
| Sessions: health, stop, restart, crash fallback | **validated on hardware** |
| Real install on `/vendor`: atomic swap, labels, `/vendor` read-only afterwards, natartos removed, `/vendor` otherwise byte-identical to stock | **validated on hardware** |
| In-place switch with a running executable on `/vendor` | **Validated on hardware for the earlier lease-probe build**: the old executable stayed linked at its published path and `/vendor` remounted read-only. |
| Same-content reinstall of the running version | **validated on hardware** (2026-12-07, stack build v0.3.0-c02ab090): healthy at 40 s, `/vendor` read-only, boot start armed. That build withdrew old versions to `.retired-*` instead of deleting them; immediate deletion of idle versions and of such leftovers is **not yet validated** on hardware |
| First install of this design over a version installed by the earlier `tgd` | **validated on hardware** for the build that withdrew versions (2026-12-07): the previous version was renamed to a `.retired-*` entry and `/vendor` remounted read-only. Immediate deletion **not yet validated** |
| `/vendor` remounts during an install, and `tg` commands run in parallel with it | **validated on hardware** (2026-12-07): only two `EXT4-fs (mmcblk0p15): re-mounted` kernel lines (the finalize after the install), no umount; two parallel `tg status --json` and a `tg config` all exited 0 with no lock error. SELinux was permissive for the whole run, so the install lock under enforcing is **not tested**; rollback and revert are **not tested** on hardware |
| Deletion of idle versions and leftovers, a busy executable or mapping-only version kept, low space (refused during a RAM try), a full RAM try, uninstall with a busy version | Host-tested only; the tests simulate free space, the tmpfs and its underlay. **Not yet validated on hardware.** The accepted race (an external exec resolving a path just before the lease probe) is not tested |
| One install receipt (a failed swap leaves current unknown, a commit over an unsettled update keeps its rollback target), receipt-aware low-space cleanup, boot rc preserved on pre-swap failure, identical receipt sync failure, refusal of a broken rollback index, a switch target pinned through concurrent commits | **Host-tested only**, not validated on hardware. The reinstall results above predate these changes. |
| Upload isolation and first-install cleanup, incompatible bundles refused before install, identical retries preserving rollback, health bound to the loaded directory, stale `settle`/`revert`, boot-setting and read-only failures | Host-tested only, including both host/bundle pairings against the previous protocol. **Not yet validated on hardware.** |
| Session admission racing uninstall; boot skips a contended install lock without waiting for a late BACK window | Host-tested only. Shared locking from the boot domain, the skip and the subsequent trigger state are **not yet validated on hardware**. |
| Mods and host sessions in `dji_services` | **validated on hardware**, under enforcing (before sessions became permissive) |
| Boot start: `ctl.loadrc` of the runtime rc, its `on property:` action, `tgd boot` in `dji_services` | **validated on hardware** (kill-switch boot; a boot that takes over the UI, 2026-12-06) |
| `tg boot on\|off\|never` (the order of arm, disarm and the kill switch) | host-tested (`host/core/test/install.test.ts`, against the host `tgd`); **not yet validated** on hardware |
| Labels persisting across a reboot, nothing starting by itself | the old tree in `/data/vendor` did **not** keep them on one unit (01.00.1600: relabeled to `vendor_data_file` at every boot, boot start fell back to the stock UI) but did on another 01.00.1600 unit (cause unknown); `/data/tinkerglass` keeps them: **validated on hardware** (01.00.1600, 2026-12-08: a 0.3.0 tree moved by the commit, then a power-cycle started the platform by itself) |
| `tg reboot` / `tg shutdown` from a host session (hub, link and apps stop first; `sys.powerctl reboot`, or SysMode level 6 as the power button) | **validated on hardware** (2026-12-01): back on USB ~20 s after a reboot; switched off like the stock power-off (charger mode on USB), on again with a normal press. A kernel power-off (`sys.powerctl shutdown`) is not used: the power MCU then ignored the button until a 30 s press |
| Reboot / power-off over the control link, the web app's only way (core.link's `power` writes the same `run/power.req` as `tgd power`) | host-tested (`device/core/link/test`); **not yet validated** on hardware |
| Bypass key at boot | **validated on hardware** (BACK taps at power-on: stock menu for that boot; tested by hand, recorded 2026-12-01) |
| ADB enable while the UI is stopped or crash-looping | **not yet tested** (expected to work: the handler runs in `dji_network`) |
| core.display detour, GUI-hide lease, `EVIOCGRAB` block | **validated on hardware** |
| Background suppression while a shown GUI lies over an app's picture (layer opacity only; visibility and key focus untouched) | **validated on hardware**: background gone, OSD shown during the stream, menu and BACK work afterwards; unit host-tested (`device/core/display/test/bgsupp.test.ts`) |
| Key filter in core.display | host-tested (`device/core/display/test`); **not yet validated** on hardware |
| core.menu: entries from manifests, apps started with fork/exec | **validated on hardware** |
| UI toolkit and settings app (self-drawn frames on the video plane, buttons, screenshots, save, reload) | **validated on hardware** |
| Popup mode (the settings card drawn by the UI itself through core.display, live GUI around it, BACK closes it; each frame copies and redraws only what changed) | **validated on hardware** under enforcing; the frame protocol (`tg_popup.h`: changed area, seqlock) host-tested (`device/core/display/test`) |
| Settings applied through `run/reload.req` from the web app | host-tested; **not yet validated** on hardware |
| Launch requests (`device/sdk/tg_request.h`: one file each, claimed by rename) from the console, tgd, core.link and `tg dev open`; apps the console starts after a change that needs a reload (`run/launch.after-*`, handed to the new UI once it runs) | host-tested (`device/core/menu/test`, `device/core/settings/test`, `device/core/link/test`, `device/runtime/tgd/test`); **validated on hardware** for `tg dev open pcdisplay` and the console's Apps toggles (Screen Cast, Network), in a permissive session (2026-12-07); **not yet validated** from core.link, for apps started after a reload, or under enforcing (SELinux: core.menu renames files in `run/menu/` it did not create) |
| Tinkerglass console (core.settings opened with `tg dev open core.settings`): Home with status pills and LIVE footer, Apps, Settings, a mod's setting toggled live and confirmed by `tg config` | **validated on hardware** (2026-12-07, permissive session); the setting changed back afterwards. A reload-requiring change, Logs and the physical-key route More > Tinkerglass **not yet validated** |
| PC Display from the console's start: `tg dev open pcdisplay` starts the bridge, core.display hides the GUI plane, BACK ends it (bridge log "Back clicked", GUI plane restored, Home again) | **validated on hardware** (2026-12-07, permissive session); no PC connected, so the status pill's Ready, Serving and back to Ready is **not yet validated** |
| Loader health reports: written at the first frame and at 10/20/30 s only, nothing in between (flash wear) | **validated on hardware** (2026-12-07): polling `run/health` every second for 60 s after a start showed changes at the first frame (about 7 s) and at 10, 20 and 30 s, and none in a later 40 s window |
| PC Display: bridge, hardware decode, display output, BACK exit, also under enforcing | **validated on hardware** with eyepiece-pc 0.3 |
| Background mod: uploaded picture | **validated on hardware** |
| Background presets (shipped JPEGs served by the mod), live refresh | host-tested (`mods/background/test`); **not yet validated** on hardware |
| OSD fonts (`osd_fonts`): own atlases for the Betaflight/INAV overlay (`font`, `icons`) | **validated on hardware** with an aircraft sending a Betaflight OSD: text and symbol layers composed on the goggles, the live switch between them and back to DJI's; the INAV canvas **not yet validated**; composition and damaged packs host-tested (`mods/osd_fonts/test`) |
| OSD fonts (`osd_fonts`): glyphs of the goggles' four OSD text faces from an atlas (`goggles_font`) | bundled atlases **validated on hardware** as a separate library (DJI's spacing kept, icons and other fonts untouched, `dji` serves nothing); atlas checks host-tested (`mods/osd_fonts/test`); upload from the app and both parts active in one UI **not yet validated** on hardware |
| Sounds mod (sets, live setting with preview, volume slider) | **validated on hardware**; loudness per volume step not yet judged by ear |
| Analog (`analog`): loading the radio on the goggles, picture (NTSC, colour), search, channel change, leaving to O4 and back, recording, the Album, the no-signal message | **validated on hardware** on the bench (2026-12-08, one transmitter on R6): an O4 Pro air unit linked after analog. Since then the files moved to the data tree: there only the start and the picture are validated |
| Analog: the best of the four antennas, the slow DC correction | **validated on hardware** on the bench (2026-12-08): 120 starts and channel changes, 24 changes of gain and 60 s of picture without a lost sample, 1043 changes of antenna; after the changes for a running O4 aircraft again 60 starts, 24 changes of gain and 60 s; host-tested (`mods/analog/test/antenna.test.ts`) |
| Analog: in flight | one short flight close to the pilot (2026-12-08, one battery): good picture |
| Analog: from O4 to analog while the O4 aircraft stays on | **validated on hardware** (2026-12-08): 12 of 12 radio starts did not link with the aircraft; 5 of 5 switches from a running O4 picture needed one radio start, about 5 s; also by hand from the menu |
| Analog: no screensaver; the UI starting with analog on and no O4 aircraft; the radio staying off O4's channels while the picture is paused | **validated on hardware** (2026-12-08, over USB): a forced screensaver closed 3 of 3 times, 5 of 5 starts, 6 of 6 pauses; 24 analog sessions in a row; 3 of 3 session stops left the stock radio and its service running. With an O4 Pro on, switching there and back and the channel list by hand. Not repeated without the cable |
| Analog: refusing to leave O4 while its aircraft is armed | **validated on hardware** (2026-12-08, O4 Pro armed on the ground): ANALOG refused while armed, accepted once disarmed; the service's own refusal with a simulated aircraft. Not yet tested in flight, or with another aircraft |
| Analog: lines written just before the panel draws them, the panel set to the camera's rate | **validated on hardware** on the bench (2026-12-08, one NTSC camera): about 27 ms from camera to eye (43 flashes), before about 42 (2 flashes); 12 of 12 starts from a recording set once; live more than 100 s without another setting; to O4 and back by hand. A cold start of the camera and a flight: **not yet tested** |
| Analog: the Album with the panel set to the camera's rate | the panel stood still after a video, and the goggles restarted in the end (2 of 2, found 2026-12-08). Since the panel is given back in a mode of DJI's: 4 of 4 videos, the media service kept running |
| Analog: the gain by what a change would save, the antenna changed before a fade, shorter waits in the radio's program | **validated on hardware** on the bench (2026-12-08, one transmitter, carried through rooms and waved about): 7 changes of gain in 148 s, 30 min without a restart of the radio; host-tested (`mods/analog/test/gain.test.ts`, `antenna.test.ts`). A flight: **not yet tested** |
| Analog: a change of gain without a gap at 10 MHz (the held search sent to its state 1), the DC offsets learnt again after it | **validated on hardware** at 10 MHz (2026-12-09): 2138 changes of gain on the bench (340 one by one, 1798 at 10 a second), no radio assert, no lost sample; one outdoor flight (two batteries): the gain behaved better behind a wall. The offsets learnt again ran in that flight, not measured on their own; host-tested (`mods/analog/test/offset.test.ts`) |
| Analog: PAL, with the panel at 50 Hz | on the goggles with a synthetic signal only (2026-12-08): 8 of 8 starts, 11 of 11 switches between PAL and NTSC while it is shown. With a PAL camera: **not yet tested** |
| Analog: NTSC colour with a weak burst | **validated on hardware** with one bench transmitter on R2. The decoder accepted the burst on 99.99% of lines in a three-second capture. |
| Analog: PAL colour with a weak burst, PAL line comb | synthetic signals only (2026-12-08): decoding takes 12 of the 20 ms of a field on the goggles. With a PAL camera: **not yet tested** |
| Analog: the click filter (single-sample spikes of the demodulated video) | Host and Arm reference comparisons pass. On the goggles, the fused decoder reproduced the previous filter's pixels on a saved NTSC capture and used less CPU. Its effect on a live weak picture has not been checked with matched fields. |
| Analog: 20 MHz reception (setting `bandwidth`, default 20 MHz) | **validated on hardware** on the bench (2026-12-08, R2): 411 s of one picture without a break at a strong link; at -70 dB 20 MHz with the pair average had less grain than 10 MHz in 4 of 4 interleaved windows; 10 of 10 starts from digital without a retry. With all four receivers and two antennas combined (2026-12-09): 0 % of samples lost, the radio's core at about 37 of the 41 cycles a sample it has. Flown twice at 20 MHz on earlier builds (2026-12-09); this build in flight: **not yet tested** |
| Analog: gain changes without a gap (forced search state 1), both bandwidths | **validated on hardware**: 10 MHz 340 changes and a 1798-change stress without a failure. 20 MHz with four receivers: every change applied with 0 samples lost, but L1C stalls into an assert and the radio restarts about once in 500 to 1000 changes (stress at one change every 100 ms, 2026-12-09: after 256, 467, 995 and 1598 changes); flights so far changed gain about once a minute. Writing the receiver group before the change did not help; the search's own two receivers instead did not stream. In flight: **not yet tested** |
| Analog: the ring at 0x732f0000, 6 subframes (stock's own dump reaches 0x732effff at 20 MHz) | **validated on hardware** (2026-12-09): with our dump stopped, stock rewrote 0x73200000..0x732effff at 20 MHz with 16-bit I/Q, inside the old ring's first 448 KiB; 0x732f0000..0x733bffff did not change. After the move: no inserts in a four-antenna capture, the picture at 20 MHz with four antennas without lost samples. Best one and Two combined at 20 MHz with the shorter ring (3 ms instead of 4): the picture without lost samples on the bench; antenna changes while moving: **not yet tested** |
| Analog: all four antennas combined (setting `antennas`, default All four: the dump engine's 8-bit I/Q of four antennas, combined on the goggles, gain up to +35 dB) | Host-tested: `mods/analog/test/mrc4_test.c` (simulated FM: +5.5 to +5.9 dB with four equal antennas, +2.9 dB with two of four, nothing lost when three are weak or missing), and the NEON build against the plain loop in qemu-aarch64 (the same phase bytes). **Validated on hardware** on the bench (2026-12-09): 10 and 20 MHz without lost samples, the radio's core at about 27 and 35 of the 41 cycles a sample it has, the goggles' CPU as with two antennas; the picture clean behind two walls, carried there twice, and the gain at +35 dB on a -75 dB signal. Before the gain model knew the 8-bit rounding the picture stayed out for a minute at +3 dB (fixed). Until the ring moved past stock's 20 MHz dump (below) loud 16-bit inserts tore lines every 4 ms; after the move a 350 ms capture had a flat envelope and no phase jumps on any antenna (2026-12-09). That it beats one or two antennas on a weak link: **not yet measured**. In flight: **not yet tested** |
| Analog: two antennas combined (setting `antennas`, Two combined) | Host-tested: `mods/analog/test/pair_test.c` (simulated FM: +2.4 to +2.9 dB with two equal antennas, nothing lost with a weak or missing second) and `ph8x2_asm.c` (the hook's assembly against C in qemu). **Validated on hardware** on the bench (2026-12-09): 10 and 20 MHz without lost samples, two antennas in 100 % of frames after the path modes are aligned, the picture clean at a strong link and behind two walls. That it beats one antenna on a weak link: **not yet measured**. In flight: **not yet tested** |
| Analog: antennas moved to one path mode (calibration table and result copy in the radio's RAM) | **validated on hardware** (2026-12-09): antenna 1 forced from mode 3 to 2 gave a clean pair with antenna 2 at once, 2+0 and 1+3 became staggered as their modes predicted; the picture stayed clean with all four aligned. RAM only, a radio start brings the calibration back. O4 after leaving analog with the modes still moved: **not yet tested** |
| Analog: the radio's USB transfers in 32 KiB (pool entries pointed at free radio RAM) and the frame on the hook task's stack (DTCM) | **validated on hardware** (2026-12-09): raw streams up to 123 MB/s without loss, the copy from DTCM 3.5 times cheaper; O4 linked normally after the patch. Over a radio start the patch is gone with the hook |
| Analog: the settings `bandwidth`, `antennas`, `click_filter`, `temporal_filter` | host-tested (`mods/analog/test/settings.test.ts`: the file is read with defaults, and each filter switch turns its filter off). The restart for another bandwidth or antenna setting with `tg config`: **validated on hardware** (2026-12-09). The console rows: **not yet tested** on the goggles |
| Analog: at range, next to other transmitters | **not yet tested** |
| Analog: DJI's double tap for the camera view ignored while analog is on | host-tested (`mods/analog/test/entry_test.c`). The crash it prevents was seen on hardware twice (2026-12-09): a tap in analog left the corner grey, the next one aborted `dji_media_server`, which then aborted on every restart until a power cycle. **Validated on hardware** (2026-12-09): double taps in analog did nothing, DJI's camera view opened and worked in O4 mode, and was ignored again after switching back to analog. |
| Analog: asked for while DJI's camera view is on | host-tested (`mods/analog/test/entry_test.c`). The bug was seen on hardware (2026-12-09): the view's pipeline holds the GUI's planes, the picture failed to start four times and the screen stayed black. Now the entry worker turns the view off with the double tap's own toggle, waits up to 8 s for VstManager's OFF and 1.5 s more, then starts the service; a view that stays on refuses analog with a message. **Validated on hardware** (2026-12-09): with the virtual liveview on in O4 mode, Select Aircraft > Analog turned it off in 0.3 s and the picture started 2 s later, no screen refusal, no `dji_media_server` abort; a double tap right after was ignored. The refusal path (a view that stays on) could not be forced: **not tested** |
| Analog: full-rate fields recorder | Earlier recorder build, bench, one NTSC camera, permissive SELinux (2026-12-08): 16,387 fields in 274 s, zero drops reported by the ring, 13.78 MB/s. A 10.6 s slice exported at 60000/1001 fps with 637 distinct pictures in 637 frames. This PR's Record handoff, card checks, naming and export changes are host-tested only, and so is finding DJI's clip in the folder DJI fills after `100MEDIA` (`101MEDIA` and on; `mods/analog/test/fieldrec.test.ts`, `rollover`). Enforcing SELinux, PAL capture, CPU cost, a full card, removal and power loss have not been tested on goggles. |
| Analog: own takes (`recording` = `H.264 full rate` or `Raw full rate`) in `TINKERGLASS/ANALOG`, converted to MP4 after the take | **validated on hardware** in part, on the build these sources came from (same recorder and converter, an earlier receiver; Goggles 3, NTSC, exFAT card, permissive SELinux, 2026-12-09), not on this branch's build: three raw takes of about 38 s under a Screen Cast with a viewer lost 0 of 2285, 2296 and 2257 fields (queue peak 16 to 27 of 32); two conversions ran at 0.60x real time with the picture on and 0.43x with a cast and a viewer, live view 29.9 to 30.0 fps (lowest 2 s sample 29.76) and the cast's viewer 29.9; one MP4 held 2156 pictures for 2156 fields, 35.969 s, and decoded with `ffmpeg -xerror` without an error (so `keep_raw` is off by default since 2026-12-09, with the check before the deletion as the guard); DJI's clip counter (`dcf.file_no`) stayed at 1763 through eight takes; the card's directory sync worked. One 769 ms break of the analog stream came as the first conversion ended; its cause is not proven (the radio's log has such breaks without a conversion too). **Not yet validated on hardware**: DJI's recorder starting during a conversion, a take started during one, a killed converter and a real power loss, the pace with analog off, more than one take compared picture by picture, SELinux enforcing, FAT32 parts, PAL. Host-tested: `mods/analog/test/convert.test.ts`, `fieldrec.test.ts`, `entry.test.ts` |
| Analog: service (crashes, hangs, a stop at any moment, a killed service), channel list, Select Aircraft row, decoder's masking of bursts | host-tested (`mods/analog/test`) |
| Screenshots (`tg dev snap`) and buttons (`tg dev key`) | **validated on hardware** |
| Hub: lifecycle under `tgd`, IMU fan-out, the MCU stop on every exit path (I10) | host-tested with a fake MCU (`device/core/hub/test`); **not yet validated** on hardware |
| Hub socket from the ADB shell (`su`) in a permissive session | **validated on hardware** (under enforcing `su` may not connect) |
| PC Display head tracking through the hub | host-tested (`mods/pcdisplay/test`); **not yet validated** on hardware |
| Web app on hardware (connect, install, remote, PC Display panel) | **not yet tested** |
| `tgd usb switch` in a host session (`ctl.loadrc` of `boot.rc` and the switch from the session's domain; the page reconnecting without a new device choice) | **validated on hardware** from an init service (`tinkerglass_usbswitch`): `ctl.loadrc` of `boot.rc` and the function setup work from the session's domain, the mode binds in about 0.2 s, ADB is back in it. A first try from a detached child of the ADB shell hung the goggles (init's `stop adbd` kills adbd's whole cgroup between `none` and `tinkerglass`: USB unbound, screen dark until a power-cycle, the unsynced boot trigger lost). A session started from the shell dies with adbd as well, so the host switches before it starts one or starts it again afterwards |
| USB mode at boot start (control 0/1, video; ADB without DUML), BACK bypass leaves stock USB, `tg stop`/install keep USB, `tg-usbd` restart | **validated on hardware** under enforcing (fw 01.00.1600, Windows 11 host); Linux and macOS hosts **not yet tested** |
| The permissive switch (`tgd boot` and the host) | covers the kernel's checks only: init's property service keeps enforcing, so the shell can't change the USB mode or other protected properties |
