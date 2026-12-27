# Emulation: what is stood in for, and the state

## How the app is made to run

The stock sampler app is an ARM program on an embedded Linux board.
The DJS-1000 uses `EP113_Main_R` and the SP-16 uses `EP085_Main_R`. `scripts/setup.sh` unpacks the unit's own root
filesystem from the update file. `scripts/run.sh` runs the program there, unmodified, under `qemu-arm` in user mode: QEMU
translates the program's instructions and hands its system calls to the host's Linux kernel, with no guest kernel and no
emulated board. The program runs in a chroot inside a user namespace, so no root is needed. What the board's drivers did is
missing on the host, so a small preloaded library (`libdjsdev.so`, from `shim/djsdev.c`) answers for them.

The method is a loop. The shim logs every call the app makes to a device, the app is run, and where it stops shows the next
thing to answer. Roughly in the order the app asks:

1. **The shim is built for the app's ABI.** The app uses glibc 2.13 and soft-float, so the shim is compiled that way and
   linked against the device's own libraries.
2. **Simple devices.** The backlight and GPIO get `/dev/zero`. A device the app polls gets one end of a socket pair, so its
   `epoll` works.
3. **The panel and the touch strip.** Both talk over SPI. The shim behaves as Pioneer's own driver does (its GPL source is
   the reference): a timer, and a reply frame with an identifier and a CRC. Without a valid reply `main()` waits for ever for
   the panel's handshake.
4. **The sound devices.** The app would not finish starting, and the panel looked dead. The cause was the audio device and
   not the panel. The shim now gives the app three ALSA devices on `null`, each with exactly two channels, 24-bit samples
   and 64-frame periods, and paces the output to 44.1 kHz.
   That pace is kept by the host's clock, the same the app reads the time on, so it has one clock for its sound and for
   the link, as the unit has. The virtual deck's sound card runs a little apart from it (a few hundredths of a percent):
   the deck leaves a frame of sound out, or plays one twice, as often as keeps what waits to be played steady, which is
   not heard. `--pace` makes the sound card the app's clock instead (`pace <ppm>` on the deck link): steadier sound, but
   then the app's sound and the link's beats are on two clocks, and a DJS synced to a player swings.
   In WSL the host's clock is steady only when one service keeps it. WSL keeps it to Windows' clock, and Ubuntu's
   `systemd-timesyncd` to an internet server: when the two are apart, as by 0.8 s once, they pull it to and fro, some
   7 % slow or fast for seconds and stepped by up to a second. That was measured as "WSL's clock 7 % fast", and it
   made a synced DJS swing by 3 to 10 BPM. The launcher says so when that service runs (see the running guide).
5. **Storage.** The USB stick is a folder of the host, announced to the app through the unit's own `/proc` message queues.
   The data partition and the pad calibration file are made by `run.sh`.
6. **A screen.** The app draws through X, so `run.sh` starts a hidden Xvfb. The shim drops the request to close the window,
   because the app hangs half shut down if it is closed.
7. **The boot flow.** `scripts/guest/init.sh` stands in for the end of the unit's start-up script: it runs the stick's
   `autoexec.bin` first on DJS-1000. On SP-16 it starts the official
   application before running the image so a boot menu can find the process
   and hand over the panel and screen.

For debugging, every intercepted call is logged with a `[djsdev]` prefix, `run.sh` takes extra `qemu-arm` arguments (`-g` for
gdb), and a thread's name is visible on the host in `/proc/<pid>/task/*/comm`.

## SP-16 profile

The SP-16 deck and shim use the same 128-byte panel frames and
little-endian CRC as the DJS-1000. The SP-16 writes its input words
big-endian, uses a 3 ms panel timer and packs mono lamp on and dim bits
into separate fields. The controls use the SP-16's encoder, pot and pad
offsets. At startup, the emulator creates a neutral `padcalibration.xml`
in the SP-16 data directory when the file is missing.
The stock firmware flashes all 16 pads red when it has no valid calibration.

The SP-16 firmware opens these PCM streams at 44.1 kHz with 64-frame
periods and two periods per buffer.

| Device | Direction | ALSA channels | Format | Backend |
| --- | --- | --- | --- | --- |
| `hw:ak4458audio,0` | Playback | 16 | S16_LE | Master stereo: MAIN from slots 12 and 14, or OUT 3-4, 5-6 or 7-8 (slots 8 and 10, 4 and 6, 0 and 2) |
| `hw:ak4452audio,0` | Playback | 2 | FLOAT_LE | Headphones stereo |
| `hw:ak4452audio,1` | Playback | 2 | FLOAT_LE | Analog send to the null PCM |
| `hw:ak4452audio,0` | Capture | 2 | FLOAT_LE | Stereo deck input |
| `hw:ak4452audio,1` | Capture | 2 | FLOAT_LE | Silent analog return |

The format is the firmware's. The four AK4452 streams also take S24_LE (24 bits
in a 32-bit word) and S16_LE, which other apps for the SP-16 ask for. The
emulator converts whichever the app set.

The app assigns a track to an output pair in MIXER > OUTPUT SETTING (OUT
ASSIGN). In the default ASSIGN MODE, M+6CH, MAIN still carries the whole mix.
The deck link carries one pair as the master output, MAIN unless `out <0-3>`
chooses another (0 MAIN, 1 OUT 3-4, 2 OUT 5-6, 3 OUT 7-8). The deck's
switch sends it, and `Session.out()` does from a script.

The firmware writes all three playback streams in sequence. The master write
paces the playback thread once per period. The two capture threads each use
their own deadlines.

## What is stood in for on DJS-1000

What `djsdev.c` stands in for, and why:

| what | stand-in | without it |
|---|---|---|
| `/dev/backlight`, `/dev/gpiodrv` | `/dev/zero` (the app polls `gpiodrv` ~500x/s) | `BacklightManager` crashes in its own error message (passes a line number to a `%s`) |
| `/dev/subucom_spi0.1` (panel), `/dev/cdc_spi2.0` (the touch strip) | the driver's behaviour, from `subucom_spi.c`: timer, reply on `read()`, `POLLIN` | `main()` waits forever for the panel handshake (its startup object) |
| panel reply | idle frame, identifier `0x01`, CRC | `didRecievePanelComData - invalid identifier` / `UIThread (IN) - CRC Error` |
| `snd_pcm_open("hw:ak4452audio,N")` | ALSA `null` (or `$DJSDEV_PCM`), reporting exactly 2 channels like the board's stereo devices | the device does not open and startup never completes. With `null`'s own 1–32 channels the audio thread crashes |
| `socket(AF_PACKET, SOCK_RAW, ETH_P_IP)` (`UDPRecvManager`) | a socket that receives the Pro DJ Link broadcasts of the host's network (see below). `bind`/`setsockopt` succeed | needs CAP_NET_RAW. The thread carries on with -1 and crashes |
| `snd_pcm_readi` on the input | the sound the virtual deck sends, as the 24-bit-in-32 samples the app expects. Silence without it. With `$DJSDEV_IN_DELAY` (set by `DJS_INPUT_DELAY`) a steady delay, kept by dropping or repeating a frame now and then | |
| `snd_pcm_hw_params_set_format` on the board's devices | only S24_LE is accepted (24 bits in the low three bytes of a 32-bit word), as on the unit, so the app settles on it there too: 64-frame periods, 2 of them | `null` accepts 32-bit float, which the app tries first: the app works, but what a mod sees in the sound path is not what it would see on a unit |
| `snd_pcm_writei` on the outputs | the master's is paced to 44100 frames a second (by the deck's sound card when a deck plays it), and both outputs' sound is kept for the virtual deck | `null` takes sound as fast as it is given, so the app's audio thread spins: a core and a half burnt, startup 3 minutes instead of 30 s |
| `/root/data/PadCalibration.xml` (the unit's data partition) | made by `run.sh`: 336 for every pad | the app takes every pad as held for ever and blinks them all red, see [panel-protocol.md](panel-protocol.md) |
| `/proc/udev_usb1`, `/proc/udev_usbctn1` (Pioneer's `fs/proc/udev_usb.c`, `udev_usbctn.c`: system-wide message queues udev writes to, a message kept until some reader takes it, one beginning with `0` emptying the queue) | a file in the guest's `/tmp` per queue, shared by every process (`init.sh`'s shell writes what udev would), handed to the app through a socket pair. `umount()` succeeds | no drive: "Save To: ---" |

The frame buffer, `/dev/fb0`, is stood in for as well, for apps of one's own that draw to it. The stock app and the boot
menu draw through X. The stand-in is one page of 800 x 480 RGB565, a file in the guest's `/tmp` that the app maps as it
would the frame buffer. Once an app maps it, the shim copies the rows that changed to the virtual deck's screen, as it
does with what `XPutImage` draws. It copies them when the app waits for the vertical blank or pans. When no such call
follows within some tens of milliseconds, it copies them again. It also copies them about every 50 ms when the app makes
none. The GPU's driver is refused the stand-in. An app whose GLES2 start then fails, and that falls back to drawing in
software, as app-template v2 apps do, shows on the deck. Such an app gets no mouse events, so a touch on the deck's
screen reaches it as the unit's touch panel does, in the panel's frame: the raw reading the factory calibration maps to
the point, held for at least 100 ms. The reading stays inside the rectangle app-template v2 takes as a contact, so
with the factory calibration the outer 20 pixels or so of the screen are out of reach, as on a unit. An app that draws
through X gets the touch as a mouse press there. A touch keeps the way its press took until it is lifted.

A stand-in device is a socket or a file in `/tmp`, but in `/proc/<pid>/fd` it reads as its device: a stick's boot menu
waits until the official app holds `/dev/subucom_spi0.1` before it stops it, as on the unit. While a stick's boot menu
starts, `init.sh` leaves a line for the deck's status bar (`/tmp/djsdev-status`). The first screen drawn by any
other program than the app `init.sh` started, through X or the frame buffer, clears it: the menu's, or an app's it
started.

The unit's internal storage (the eMMC, a FAT volume on `/mnt/emmc`: the factory samples and projects) is a folder of the
host too, `$DJS_EMMC`, bound on `/mnt/emmc` by `run.sh` when it is set (`start.py` passes it on). It holds a `PIONEER DJ SAMPLER`
folder, as the stick does. The app lists its projects under OPEN, Internal. Without `$DJS_EMMC` the folder `emmc/` in the unit's data folder is used if it holds a `PIONEER DJ SAMPLER` folder, else `/mnt/emmc` is empty. The factory
content is Pioneer's and the sample packs' makers': copy it off a unit of your own and keep it out of this repository.

The USB drive is the host folder `usb/` in the unit's data folder (`$DJS_USB`), bound on
`/media/usb1/sda1` by `run.sh`. The app (`UsbMountManager`) takes `mount <path>`, `umount <path>`, `do_umount <n> <path>`
(which it writes itself for USB STOP), and `connect` / `disconnect` on the
second queue. On mount it creates `PIONEER DJ SAMPLER/{Projects,Samples,
Scenes}` there. SAVE writes `Projects/<name>.prj` and `System/recent.list`.
`usb 0` / `usb 1` on the command pipe unplug and plug it, through
`init.sh unplug` / `plug`, which do what udev does (`connect`, the stick's
autoexec, then `mount`). `DJSDEV_USB=0` starts without it. As on the unit, an
app started again while the stick is in is told nothing of it unless the
queues are written to again (a patch that restarts the app has to). After a
stick's `autoexec.sh` returns, `init.sh` warns if a process is still in
`/mnt/iso`: on the unit that image could then not be unmounted, and the
stick would stay busy (USB STOP hangs). The unit's console, where such a
process may send its output, is `$DJS_HOME/run/console.log`. The unit's settings partition, `/root/data`, is
`root/data` in the rootfs, or the folder `$DJS_DATA`: an empty one is a unit
as it left the factory.

## A stick's autoexec.bin

On the unit, udev's rule for a USB stick (`12-usb-memory-auto-mount.rules`)
mounts it and runs `/root/pdj/decrypt_autoexec.sh <mount point>` before it
tells the app of the mount. If the stick holds `autoexec.bin`, that script
opens it with the unit's own key, mounts its contents and runs its
`autoexec.sh` with the stick's mount point, as root. This workflow alone
does not make a script safe. A script can write wherever its permissions allow.

The emulator does the same with the USB folder's `autoexec.bin`:

- `run.sh` opens it at start (`tools/decrypt_upd.py --raw`, a loop device
  would need root) and puts what it holds on `/mnt/iso`. It must hold an ISO
  9660 file system. The names come out as Linux shows them, in lower case.
- `scripts/guest/init.sh` runs inside the root filesystem in place of the end
  of `apl_start`: it runs the stick's `autoexec.sh` and then starts the app,
  which is the order on a unit switched on with the stick in. `usb 1` on the
  command pipe runs it again before the mount is announced, as plugging the
  stick in does.
- The app is started once and not watched on the unit, so an autoexec may
  stop it and start it again. The emulator ends only when neither the app nor
  a boot menu from the stick (`/tmp/bootmenu`) has run for 25 seconds.
  `pidof` and `killall` in `/opt/djsemu/bin` find the unit's programs, which
  `/proc` here names `qemu-arm-static`.
- The guest has a PID namespace of its own, so its `/proc` shows only its own
  processes. A program that stops the app by name never reaches another
  slot's. With PRoot the guest sees the host's `/proc` instead. There the
  shim, `pidof` and `killall` tell a slot's processes by the `DJSDEV_TAG` in
  their environment: a listing of `/proc` skips another slot's, and `kill()`
  of one fails as if it had gone. An emulator without a slot has no tag, and
  keeps to the processes without one.
- A slot's first start copies its unit's [data folder](running.md#data-folders). A copy
  that stops part way is done again at the next start.
- With extra qemu arguments (`-g` for gdb) `run.sh` starts the app alone, as
  before.

Stock behaviour is unchanged by all this: the regression session comes out
the same, with no patch and with one that does nothing.

## Apps for Linux 6.12

`start.py --app ID` runs an app built for the open Linux 6.12 kernel instead of the official one. The kernel itself
is not run. `scripts/linux612.sh` lays out the unit's `/dev` and `/sys` as that kernel shows them,
`scripts/guest/linux612.sh` starts the app from its `app.ini` with the boot menu's environment, and
`shim/linux612.h` answers for the devices:

- the panel (controls, lamps and touch screen) on `/dev/spidev0.1` and the touch strip's chip on `/dev/spidev2.0`
- the GPIO chips, through the kernel's current line interface
- the frame buffer, the sound cards and the MIDI port, shared with the stock profile

Settings go in the folder that `data=` in `app.ini` names, or in `data/ID` without one. `/lib` and `/run` are made new at
each start, so an app may put its own loader in `/lib`.

Both hard-float and soft-float apps work, with their own C library and `libasound` or the unit's. The shim is preloaded
in two builds, and each loader reports the one it cannot use. That line in the log is harmless.

What does not work:

- a statically linked app, or one that carries ALSA inside its own program: the shim cannot reach it
- the GPU and the kernel's display interface (KMS): draw to the frame buffer
- choosing such an app in the boot menu: use `--app`
- `DJS_PROOT=1` with PRoot 5.1: file checks by a newer C library fail in the folders the emulator adds

The unit's own libraries can be seen here but not on the unit, so an app that forgot to bring one still starts.
Test on the hardware before a release.

`tools/test_linux612.py` builds a small app for this kernel, runs it and checks all of the above that works. Give it a
free slot: `DJS_SLOT=90 python tools/test_linux612.py --unit sp16`.

## The display

The app draws through X. `run.sh` starts `Xvfb` for it when that is
installed (display `:77` or the next free one, gone when the emulator
stops), so that no window shows. `DJS_WINDOW=1` puts the window on
`$DISPLAY`. That window must not be closed: on the request the app starts to
quit and hangs half shut down, its process still there. The shim drops the
request (`WM_DELETE_WINDOW` in `XNextEvent`, and the `wmclose` command sends one
to check), and `start.py` tells a live emulator from a stuck one by the
sound that arrives on the deck link, and restarts a stuck one.

With all of these the app runs without crashing (3+ minutes), panel frames
flow, `SystemManager` is constructed, and `XOpenDisplay(":0")` (WSLg)
succeeds from `main()`.

Still failing, harmlessly so far: `/dev/mem` (`readl error`), `/dev/mmcblk1`
(eMMC) and `/proc/g_midi`, `/dev/snd/seq`.

The DIN MIDI port. On the unit the DIN sockets are an ALSA card of their own (id `snddinmidi`, name `snd-din-midi`) with
one raw MIDI device, which an app finds by going through the cards. The shim stands in for that card's device files, as
card 31 (`/dev/snd/controlC31`, `/dev/snd/midiC31D0`), so alsa-lib finds it and opens it by any of its names (`hw:31,0`,
`hw:CARD=snddinmidi,DEV=0`) with handles of its own. The card answers with its information and one raw MIDI device,
and has no PCM or controls. What an app writes there goes to the deck link, where `--input-selector` reads it, and to
the log (`DIN MIDI out:`, 32 bytes a line, without the real-time bytes such as the clock, start and stop). The last
value of each control change is kept, so a client that connects later gets them first. Its input
reads the bytes of the deck link's line `midiin <hex bytes>`. The stock app does not look for the card, and the ALSA sequencer is still not there.

The network and Pro DJ Link. The app brings its Pro DJ Link stack up only
when it thinks the Ethernet cable is in: `WirelessLanMonitor::
checkEtherLanConnection` asks the Ethernet driver, on "eth0",
with the device-private ioctls `0x89fc`, `0x89fd` and `0x89fe` (the last
answers through the ifreq's data pointer: non-zero for a cable), and
`NetworkManager`'s constructor sets up with `0x89ff`. The host
kernel cannot take those (the app sees ENOTTY: no cable, "PLAYER" greyed out
on the home screen, no link), so the shim answers them: cable in. With that
the app starts its UDP threads (a message "UDP SEND START"), takes the host's
eth0 address and MAC, and does what a unit does: it announces itself on UDP
50000 as "DJS-1000" (a hello, the three claim stages, then keep-alives) with
its PLAYER No., 1 by default. It binds UDP 50000-50002 itself (sharing them),
so the broadcasts of the host's network and of its loopback reach it as they
would on a unit, and a deck on the network, with a player number other than
its own, is a linked player: SYNC and MASTER work instead of "No LINKED
Players found" (a deck with the unit's own number is a clash, and none is
linked).

The shim also gives every `AF_PACKET` socket the app (or anything in it,
a mod) opens the Pro DJ Link broadcasts as the packets it would have read on
a unit: it listens on the host side to UDP 50000 (a deck's keep-alive),
50001 (beats) and 50002 (a deck's status), and hands each datagram on as the
whole Ethernet frame (zero MAC, IPv4 from the sender's address and port to
255.255.255.255, UDP without a checksum) for a `SOCK_RAW` socket, the IP
packet alone for a `SOCK_DGRAM` one. (The app's own `AF_PACKET` socket is for
the PC link over USB Ethernet, not for Pro DJ Link. A mod's can read the
decks' packets.) Decks can be fake ones sending to the loopback broadcast
(127.255.255.255, as Deckbench does, which `start.py` runs). Under WSL2 the network is NAT: real decks on the physical
network are not seen unless WSL uses mirrored networking or a bridge.
The regression's reference was recorded again with this (the PLAYER box is
no longer greyed out).

What was found of the app's Pro DJ Link (firmware 1.22), for going on:

- The shim logs which UDP ports the app binds (it holds two sockets on each
  of 50000, 50001 and 50002) and, once per kind, what it receives there:
  50000 the claim packets (types 0x00, 0x02, 0x04) and keep-alives (0x06,
  0x0a), 50001 beats (0x28, 96 bytes), 50002 statuses (0x0a, 292 bytes). So a
  fake deck's packets do arrive.
- What the unit sends: a hello (0x0a), the claim stages and then keep-alives,
  as "DJS-1000", player 1 (`PLAYER No.`), with the host's address and MAC. And
  a short 36-byte packet of type 0x10 on 50002. And, to a deck it has heard,
  a status (0x0a, 292 bytes) to the deck's own address, UDP 50002 (not to the
  broadcast, so a listener must be bound to the deck's address, not any: the
  fake decks do). With a deck as master it asks it to hand over with a 0x26
  request to 50001 and the deck answers with a 0x27. The shim logs what the
  app sends on 50000-50002, once per kind. The unit's own datagrams, which
  the host's network brings back, are not passed to the app's packet sockets
  (the unit would be a linked player of its own network, and the "No LINKED
  Players found" message would never show).
- Its choice of the deck to sync to uses the received status packets and takes the player whose
  flags byte (0x89) & 0x5c is 0x5c (playing, synced, on air, and bit 2) with
  the lowest sync counter (0x84), failing that 0x54, 0x4c, 0x44, and last any
  that plays. The master bit (0x20) is not what it looks at there.
  SYNC and MASTER are separate parts of the application's state machine.
- What makes the unit follow a deck: its status packet must be built like a
  CDJ's. The fake decks' status packets lacked the header after the name
  (01, the subtype 03, the player, the length that follows at 0x22) and the
  "master valid" word at 0x90 (0x8000 for a rekordbox track: "only then are
  tempos from this player accepted as master", as the analysis says). With
  them the unit follows the deck (MASTER PLAYER n, its BPM, the master's beat
  in its squares, SYNC lit) and its MASTER is a hand-off. The fake decks also
  send the pitch four times (0x8c, 0x98, 0xc0, 0xc4), the play mode (0x9d),
  the beat in the track (0xa0) and the nexus byte (0xcc), as a CDJ does.
- A deck taking the master role from the unit: it sends the 0x26 request
  (to 50001), the unit answers 0x27 (accept) and puts the deck's number in its
  hand-off field (0x9f) if the deck's status says it is synced (flag 0x10).
  When the deck's status then says it is the master the unit stops being
  one, provided that status has bit 7 of the flags (0x80) set. A real player
  has it (Beat Link's status starts from 0x84, the unit's own is 0x84 or
  0xa4), the analysis calls it unknown. Without it the unit stayed a master.

Audio as configured by the app: 44.1 kHz, 64-frame periods x 2.
`hw:ak4452audio,1` ("master") 2 channels out. `hw:ak4452audio,0`
("headphone") 2 out, 2 in.
