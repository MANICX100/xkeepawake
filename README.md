# xkeepawake

<p align="center">
  <a href="https://github.com/MANICX100/xkeepawake/releases/latest"><img src="https://img.shields.io/github/v/release/MANICX100/xkeepawake" alt="Latest release"></a>
  <a href="https://github.com/MANICX100/xkeepawake/actions/workflows/ci.yml"><img src="https://github.com/MANICX100/xkeepawake/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/language-C11-A8B9CC.svg?logo=c&logoColor=white" alt="Language: C11">
  <img src="https://img.shields.io/badge/platform-Linux-FCC624.svg?logo=linux&logoColor=black" alt="Platform: Linux">
  <img src="https://img.shields.io/badge/display-X11%20%7C%20Wayland%20%7C%20Headless-1793D1.svg" alt="Display: X11 | Wayland | Headless">
  <img src="https://img.shields.io/badge/tray-XEmbed%20%2B%20SNI-2EA44F.svg" alt="Tray: XEmbed + SNI">
  <img src="https://img.shields.io/badge/dependencies-1%20(libxcb)-brightgreen.svg" alt="Dependencies: 1 (libxcb)">
  <img src="https://img.shields.io/badge/binary%20size-~64%20KB-success.svg" alt="Binary Size: ~64 KB">
  <img src="https://img.shields.io/badge/private%20RAM-~164%20KB-success.svg" alt="Private RAM: ~164 KB">
  <img src="https://img.shields.io/badge/PSS%20RAM-~242%20KB-success.svg" alt="PSS RAM: ~242 KB">
  <img src="https://img.shields.io/badge/CPU%20usage-0.0%25-brightgreen.svg" alt="CPU: 0.0%">
  <img src="https://img.shields.io/badge/threads-1-informational.svg" alt="Threads: 1">
  <a href="https://github.com/MANICX100/xkeepawake/commits/main"><img src="https://img.shields.io/github/last-commit/MANICX100/xkeepawake" alt="Last Commit"></a>
  <img src="https://img.shields.io/github/languages/code-size/MANICX100/xkeepawake" alt="Code Size">
  <img src="https://img.shields.io/github/repo-size/MANICX100/xkeepawake" alt="Repo Size">
</p>

**Ultra-lightweight, single-dependency Linux application that stops every form of sleep, suspend, hibernation, lid-switch sleep, screen blanking, DPMS power-off, and screensaver activation — with DE-agnostic system tray integration built for IceWM and beyond.**

Engineered in pure C11 with strict priorities: **1. Performance → 2. RAM usage → 3. Binary size → Minimal dependencies**.

- **Zero GTK / Qt / GLib / Cairo / libdbus / libsystemd / libX11 / libm**
- Links against **only `libxcb`** (plus `libc`)
- **Native D-Bus wire protocol** over `AF_UNIX` (with `SCM_RIGHTS` FD passing) built directly in C
- **Native X11 DPMS & MIT-SCREEN-SAVER** requests directly via `xcb_send_request`
- **Procedural 4× supersampled coffee-cup tray icon** (zero PNG/SVG/image library dependencies)
- **Single-threaded `poll()` event loop** — **0 wakeups/sec** when paused, **1 tiny packet / 50s** when active

---

## Quick Install (One-Liner)

### Using `doas` (recommended)

```sh
git clone --depth=2 https://github.com/MANICX100/xkeepawake.git /tmp/xkeepawake && make -C /tmp/xkeepawake && doas install -Dm755 /tmp/xkeepawake/xkeepawake /usr/local/bin/xkeepawake && rm -rf /tmp/xkeepawake
```

### Using `sudo` (alternative)

```sh
git clone --depth=2 https://github.com/MANICX100/xkeepawake.git /tmp/xkeepawake && make -C /tmp/xkeepawake && sudo install -Dm755 /tmp/xkeepawake/xkeepawake /usr/local/bin/xkeepawake && rm -rf /tmp/xkeepawake
```

### Build Dependency

Only a C11 compiler (`gcc` or `clang`), `make`, and `libxcb` headers are required:

| Distro | Command |
| :--- | :--- |
| **Fedora / RHEL** | `doas dnf install gcc make libxcb-devel` |
| **Debian / Ubuntu** | `doas apt install gcc make libxcb1-dev pkg-config` |
| **Arch Linux** | `doas pacman -S gcc make libxcb` |
| **Alpine Linux** | `doas apk add gcc musl-dev make libxcb-dev pkgconf` |
| **Void Linux** | `doas xbps-install gcc make libxcb-devel pkg-config` |

---

## What It Blocks

`xkeepawake` coordinates every Linux power and idle layer simultaneously and cleanly restores your exact previous X11 DPMS and screensaver settings when paused or exited:

| Layer | Mechanism | What It Stops |
| :--- | :--- | :--- |
| **Kernel / Init** | `org.freedesktop.login1.Manager.Inhibit` (`mode="block"`, `UNIX_FD`) | System suspend, hibernate, hybrid-sleep, suspend-then-hibernate, idle sleep, laptop lid-switch sleep, hardware suspend/hibernate keys (`systemd-logind` & `elogind`) |
| **X11 Display** | `DPMS` (`DPMSDisable` + `DPMSForceLevel(On)`) | Monitor standby, suspend, and power-off |
| **X11 Blanker** | Core `SetScreenSaver(timeout=0)` + `ForceScreenSaver(Reset)` | Xorg screen blanking and idle timers |
| **X11 Extension** | `MIT-SCREEN-SAVER` (`ScreenSaverSuspend(1)`) | Client-scoped screensaver lock (auto-released by Xorg even on `SIGKILL`) |
| **XScreenSaver** | `_SCREENSAVER` `DEACTIVATE` client message | `xscreensaver` idle activation (zero external process spawning) |
| **DE ScreenSaver** | `org.freedesktop.ScreenSaver.Inhibit` | KDE Plasma, XFCE, LXQt, Cinnamon, MATE screensavers |
| **DE Power Manager** | `org.freedesktop.PowerManagement.Inhibit` | XFCE Power Manager, KDE PowerDevil, LXQt power management |
| **Session Managers** | `org.gnome.SessionManager` & `org.mate.SessionManager` | GNOME, Budgie, Pantheon, and MATE idle & suspend triggers |

---

## DE-Agnostic Notification Tray Integration

1. **Primary — freedesktop.org XEmbed (`_NET_SYSTEM_TRAY_S<screen>`)**:
   - Works natively in **IceWM**, **XFCE**, **MATE**, **LXDE**, **LXQt**, **Openbox + tint2**, **Fluxbox**, **i3bar**, **Polybar**, **Awesome**, **dwm**, **KDE Plasma (X11)**, **Cinnamon**, **stalonetray**, and **trayer**.
   - Supports **32-bit TrueColor ARGB visuals** for true anti-aliased transparency, **and** automatically falls back to `ParentRelative` + 1-bit clip-mask transparency on 24-bit non-composited panels.
   - Automatically **re-docks** if your window manager or panel restarts (e.g., `icewm --restart`).
   - Built-in lightweight native XCB right-click popup menu (zero GTK/Fontconfig/FreeType dependencies).
2. **Fallback — freedesktop/KDE StatusNotifierItem (SNI)**:
   - When no XEmbed tray is present (e.g., **Wayland**, **Sway/Waybar**, **Hyprland**, **GNOME AppIndicator**, **KDE Plasma Wayland**), automatically registers `/StatusNotifierItem` over our built-in native D-Bus socket.
3. **Headless / TTY Mode**:
   - Works seamlessly without `DISPLAY` or a tray (`xkeepawake -n`) using D-Bus inhibition alone.

### Tray Controls

- **Left-click**: Toggle Keep Awake **ON** (warm steaming amber coffee cup) / **OFF** (muted grey slashed cup)
- **Right-click**: Open native menu (`Keep Awake: ON/OFF`, `Quit`)
- **Middle-click**: Quit cleanly and restore original DPMS & screensaver settings

### IceWM Autostart

Add to `~/.icewm/startup` (make sure the file is executable with `chmod +x ~/.icewm/startup`):

```sh
xkeepawake &
```

To start in the tray paused (ready to click whenever needed):

```sh
xkeepawake --paused &
```

---

## Usage

```text
Usage: xkeepawake [OPTIONS]

Options:
  -p, --paused          Start paused (toggle active from tray or SIGUSR1)
  -n, --no-tray         Run headless without a system tray icon
  -t, --timeout <DUR>   Automatically exit after duration (e.g. 30m, 2h, 1h30m, 600)
  -v, --verbose         Log inhibitor & tray events to stderr
  -q, --quiet           Suppress informational output
  -V, --version         Print version and exit
  -h, --help            Show this help message and exit
```

### Examples

```sh
# Keep awake with tray icon (default)
xkeepawake

# Keep awake for 2 hours 30 minutes, then exit and restore power settings
xkeepawake -t 2h30m

# Headless / SSH / terminal-only mode
xkeepawake -n

# Toggle a running instance from a keybinding or script
pkill -USR1 xkeepawake
```

---

## Footprint & Performance

Measured live on Linux x86_64 running IceWM (`systemd-logind` block lock + X11 DPMS/ScreenSaver inhibition):

| Metric | Measured Value |
| :--- | :--- |
| **Stripped Binary Size** | **64 KB** (Clang `-O3 -flto`) / **72 KB** (GCC `-O3 -flto`) |
| **Private Dirty RAM (`RssAnon`)** | **164 KB** |
| **Proportional Set Size (`PSS`)** | **242 KB** |
| **Total Resident RAM (`VmRSS`)** | **2.2 MB** (mostly shared `libc.so.6` + `libxcb.so.1`) |
| **Threads** | **1** |
| **CPU Usage** | **0.00%** (`poll()` sleeps indefinitely when paused; 1 packet/50s when active) |
| **Direct Shared Libraries** | **1** (`libxcb.so.1` + `libc.so.6`) |

Verify on your own machine:

```sh
make size
```

---

## Building from Source & Testing

```sh
git clone --depth=2 https://github.com/MANICX100/xkeepawake.git
cd xkeepawake
make
make test
make test-tray      # optional, requires IceWM, xvfb-run, xwininfo and ImageMagick
doas make install   # or: sudo make install
```

To uninstall:

```sh
doas make uninstall # or: sudo make uninstall
```

---

## Project Architecture

```text
src/
├── main.c      # CLI parsing, async-signal-safe self-pipe, single poll() event loop
├── inhibit.c   # Unified orchestrator for system D-Bus, session D-Bus, and X11 locks
├── x11.c       # Pure libxcb: raw DPMS/MIT-SCREEN-SAVER, core ScreenSaver, XEmbed tray, popup menu
├── dbus.c      # Zero-dependency AF_UNIX D-Bus wire client (SASL EXTERNAL, SCM_RIGHTS) + SNI server
└── icon.c      # Zero-dependency 4x4 supersampled SDF coffee-cup rasterizer (no libm/libpng)
tests/
├── test_tray.sh # Check the first icon paint in an isolated IceWM session
└── test_unit.c # Unit tests for duration parser, D-Bus address parser, and icon renderer
```

---

## License

MIT © 2026 [Daniel Kendall](LICENSE)
