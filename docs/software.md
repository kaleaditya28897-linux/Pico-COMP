# Pico-COMP software

How the firmware is put together, what each program does, where it keeps its files, and how to
build, test and install it. Hardware is in `hardware-plan.md`; the two-MCU split in `architecture.md`.

## Layers

```
firmware/core/apps/     the programs (Write, Mail, Remote, ...): portable C
firmware/core/src/      the system: main loop, dialogs, text screen, files, network streams, TLS,
                        SSH, MIME, fetch (Gemini/Gopher/HTTP), printing, VT100, BASIC, ...
firmware/platform/      portable pieces that need a platform below them: vfs on FatFs, net.h over
                        the MCU link
firmware/ui/            UI MCU: HSTX DVI text output, eMMC (PIO), microSD (SPI), USB (TinyUSB),
                        printer UART, beeper, link to the NET MCU
firmware/net/           NET MCU: keyboard matrix, BQ25798 charger + TUSB320, CYW43 Wi-Fi with lwIP,
                        TLS (mbedTLS) for the UI's sockets
firmware/host/          the same core on Linux: comp_sim (a terminal window) and the tests
firmware/common/        link protocol (link.h), pin map (pins.h), keymap
firmware/third_party/   FatFs, Monocypher (SSH crypto)
```

Everything is C11. The core never calls the Pico SDK: it talks to `sys.h` (keys, clock, power,
printer, serial), `vfs.h` (files), `net.h` (Wi-Fi and sockets) and `term.h` (the 80-column screen).
The UI MCU and the host simulator each implement those, which is why every program runs and is
tested on a PC.

## The main loop and programs

- One program is in front. `app_t` (`comp/app.h`) gives it `enter`, `leave`, `key`, `draw`, `tick`
  (10 Hz), `save` and `poll` (every loop turn, for network I/O).
- Memory: a program takes what it needs from a 200 KB arena (`app_mem`) that is emptied at every
  switch. There is no `malloc` in the core. Programs that keep running behind others (Chat) use
  static memory instead.
- Background programs (`background = true`, only Chat today) are polled in standby too, so IRC
  answers its PINGs and Matrix keeps syncing with the screen off.
- Standby: Fn+F12, the power key, or the "Screen off after" setting. The panel's 5 V is switched off
  and the loop sleeps until a key or an event. Sync keeps the machine awake while it serves.
- Dialogs (`ui.h`): prompt, password, confirm, message, choose, file picker. They are drawn by the
  main loop on top of the program.
- Global hotkeys live in one table, `core/src/hotkeys.c`. The Help screen and the printed sticker
  (`docs/hotkey-sticker.md`, made with `comp_sim --sticker`) are generated from it.

## Programs

| Program | Hotkey | What it does | Files |
|---|---|---|---|
| Menu | Fn+Esc | every program | |
| Write | Fn+F2 | text editor; find/replace, word count, print | `/emmc/docs/`, `.txt` |
| Notes | | quick notes, search, journal, outlines | `/emmc/notes/` |
| To-do | Fn+F4 | tasks with priorities and due dates | `/emmc/todo.txt` (todo.txt format) |
| Calendar | Fn+F5 | month view, appointments, repeats, alarms | `/emmc/calendar.txt` |
| Calc | Fn+F8 | calculator and BASIC | `/emmc/basic/`, `.bas` |
| Sheet | Fn+F9 | spreadsheet with formulas | `/emmc/sheets/`, `.sht`, `.csv` |
| Cards | | address book and card files; vCard import/export; prints cards, lists and address labels | `/emmc/contacts.db`, `.db` |
| Clock | | world clock, alarms, timer, stopwatch, Pomodoro | `/emmc/alarms.txt` |
| Time | | time tracker per project | `/emmc/projects.txt`, `/emmc/timelog.csv` |
| Games | | Snake, Blocks, a text adventure, a dungeon | |
| Typing | | touch-typing lessons | |
| Mail | Fn+F6 | IMAP inbox kept on the device, SMTP sending through an outbox | `/emmc/mail/` |
| Feeds | | RSS and Atom reader; Enter opens the article in the Browser | `/emmc/feeds/` |
| Sync | | web page for moving files to and from a computer or phone | |
| Remote | | SSH and Telnet | `/emmc/remote/`, `/emmc/.ssh*` |
| Browser | | Gemini, Gopher and HTTP/HTTPS as text; bookmarks, downloads | `/emmc/web/` |
| Chat | Fn+F7 | IRC and Matrix, connected in the background | |
| Terminal | | serial VT100 terminal with XMODEM | |
| Logger | | records the expansion header's inputs to CSV | `/emmc/logs/` |
| USB drive | | the eMMC and microSD as two USB drives on a computer | |
| Files | Fn+F3 | browse, copy, move, rename, delete, print; opens files in their program | |
| Settings | Fn+F10 | clock, time zone, colours, Wi-Fi, printer, page and label size, updates | `/emmc/settings.cfg` |
| Help | Fn+F1 | hotkeys and programs | |

Every program has F1 help and a hotkey bar at the bottom. Esc goes back; Ctrl+S saves; Ctrl+P prints.

## Storage

- `/emmc` is the internal 64 GB eMMC and `/sd` the microSD card, both FAT/exFAT through FatFs.
  Names are CP437 (FatFs code page 437), like the screen.
- Text files are CP437. Programs that exchange text with the outside world convert at the edge:
  - Mail writes UTF-8 `.eml` files.
  - The Browser and Feeds fold UTF-8 into CP437.
  - Sync converts text files both ways.
- Writes are atomic: `vfs_create`/`vfs_commit` write a temporary file and then rename it, so a
  power cut never leaves half a file.
- `/emmc/settings.cfg` holds settings, including the Wi-Fi, mail and IRC passwords and the Matrix access token (the Matrix password is never stored). Sync never serves
  it, nor any file whose name starts with a dot.

## Network

```
 program --> stream.h (lines, buffers, TOFU) --> net.h --> UART link --> NET MCU: lwIP + mbedTLS --> Wi-Fi
```

- **The link** (`common/link.h`, protocol 4): framed packets `[0xA5][type][len][payload][crc8]` on
  UART0. Sockets have credit windows (`MSG_SOCK_ACK`) so neither MCU overruns the other.
- **TLS runs on the NET MCU.** The UI sends `MSG_SOCK_CONNECT` with a TLS mode. The NET MCU does the
  handshake with mbedTLS (4 sessions of 60 KB each), checks the certificate against the compiled-in
  root bundle, and reports the result and the certificate's SHA-256 in `MSG_SOCK_TLS`. The UI then
  sees plain text. STARTTLS (`MSG_SOCK_STARTTLS`) upgrades an open socket (SMTP on port 587).
  - Certificates that do not chain to a root (Gemini capsules, home servers) are trusted on first
    use. Their fingerprint is kept in `/emmc/.known_hosts`, and a change is refused.
  - The NET MCU runs at 150 MHz while the radio is on and at 48 MHz otherwise.
- **The radio** is on only while a program needs it (`net_need`). It goes off a minute after the
  last one lets go.
- **SSH** runs on the UI MCU (`core/src/ssh.c`):
  - Algorithms: curve25519-sha256 with strict-kex, ssh-ed25519 host keys and
    chacha20-poly1305@openssh.com.
  - Crypto is Monocypher plus `sha256.c`.
  - Server host keys are confirmed once and kept in `/emmc/.ssh_known_hosts`.
  - The device's own key is `/emmc/.ssh/id_ed25519`. Its public line is in
    `/emmc/remote/id_ed25519.pub`.
  - Servers with only RSA or ECDSA host keys are not supported. Every OpenSSH since 2014 offers
    Ed25519.
- **Mail:**
  - IMAP over TLS (993).
  - SMTP over implicit TLS (465) or STARTTLS (587).
  - Sign-in with a password or app password: Gmail, Outlook and iCloud need an app password. OAuth
    is not supported.
- **Matrix** runs on the UI MCU (`core/src/matrix.c`, client-server API v3):
  - Sign-in with a password, or with an access token copied from another Matrix app (for servers
    that only allow browser sign-in). The server is found through `/.well-known/matrix/client`.
  - One HTTPS connection long-polls `/sync` (30 s); a second carries sends, joins and the rest, so a
    message goes out at once. Answers are parsed as they stream in (`core/src/json.c`), so a sync of
    any size needs about 3 KB.
  - Unencrypted rooms only. End-to-end encryption (Olm/Megolm) is not implemented: encrypted rooms
    show "[encrypted message]" and refuse to send. Element encrypts new direct chats by default;
    `/msg` from Pico-COMP starts an unencrypted one.
  - Each room gets a window (30 in all, shared with IRC); new messages from rooms beyond that show
    in the Matrix window.
- **Sync:** plain HTTP on the local network, behind a 6-digit PIN shown on the screen and a session
  cookie. It is meant for the home network, and it stops after 15 minutes unused.

## Building and testing

```sh
./build.sh                                   # both MCU images: build/firmware/{ui,net}/*.uf2
CC=clang cmake -S firmware/host -B build-host -G Ninja && cmake --build build-host
./build-host/comp_sim                        # the whole system in a terminal (80 x 30)
./build-host/comp_tests [name]               # program and system tests (ASan + UBSan)
./build-host/link_tests; ./build-host/fatfs_tests
```

Several tests drive the programs end to end against real servers on the loopback interface:

- Python TLS servers for Gemini, Gopher and HTTP; an IMAP, SMTP and STARTTLS server; IRC; a Matrix
  homeserver; RSS and Atom; a Telnet server.
- An HTTP client for Sync.
- A real OpenSSH `sshd` for SSH, including forced rekeying.

The crypto is checked against the RFC test vectors. `stream_real_servers` connects to public
servers when `STREAM_REAL="host:port ..."` is set.

## Installing

Two images, one for each MCU:

1. **UI MCU** (`comp_ui.uf2`): Settings > "Update firmware" (or double-tap the reset pinhole), then
   copy the file to the drive that appears on USB-C port 1.
2. **NET MCU** (`comp_net.uf2`): Settings > "Update the network chip", then copy the file to the drive
   on USB-C port 2. That entry needs NET firmware from this version or later, so the very first time
   (and after a failed update) hold the NET MCU's BOOTSEL button while plugging in USB-C port 2.

The UI warns ("The network chip needs its firmware update") when the NET MCU speaks an older link
protocol. Both images must come from the same build.

## Known limits

- None of this has run on the real boards yet: the hardware is being made. Display timing, eMMC
  and SD timing, the charger set-up and the Wi-Fi bring-up are written from datasheets and tested
  only in the simulator and the link tests.
- SSH: one session per connection, no port forwarding, no agent, no SFTP (use Sync or XMODEM).
- Matrix: no end-to-end encryption, no images or files (shown by name), no reactions or threads.
- Bluetooth is not used.
