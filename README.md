# LamePaste

### A lightweight, binary-safe command-line capture and clipboard utility.

**LamePaste** is a native C++ command-line utility that captures piped input, preserves it in a local SQLite history database, and optionally copies it to your desktop clipboard.

Pipe command output directly into LamePaste. Your captured data is saved locally, can be browsed through history, and can be restored whenever you need it.

No cloud accounts. No remote paste services. No Python runtime. Just a small native utility that does its job.

---

## Features

- **Binary-safe capture** — preserves original input bytes, including binary data and null bytes.
- **SQLite history** — stores captured entries locally with timestamps and unique IDs.
- **Clipboard integration** — automatically copies captured content to your desktop clipboard.
- **History browsing** — list previous captures and inspect previews.
- **Restore functionality** — retrieve an older entry and copy it back to the clipboard.
- **Live progress display** — animated Lamer spinner, byte count, throughput, and elapsed time.
- **Null mode** — consume and discard piped input without saving it or touching the clipboard.
- **Large-input handling** — streams input through a private temporary file instead of holding the entire capture in RAM.
- **Private local storage** — database files are created with restrictive permissions.
- **No network dependency** — all capture and history operations are local.

## Screenshots

Screenshots and demonstrations can be added here as the project develops.

---

## Requirements

- Linux or another compatible POSIX environment
- C++17 compiler (GCC or Clang)
- SQLite3 development library
- A clipboard utility for automatic clipboard integration:
  - `wl-copy` — Wayland
  - `xclip` — X11
  - `xsel` — X11

Clipboard utilities are optional if you use `--no-clipboard`.

### Ubuntu / Debian dependencies

```bash
sudo apt install g++ make libsqlite3-dev pkg-config
```

For clipboard integration:

```bash
# Wayland
sudo apt install wl-clipboard

# X11
sudo apt install xclip
```

---

## Building from Source

Clone the repository:

```bash
git clone https://github.com/lamersparky/lamepaste.git
cd lamepaste
```

Compile:

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic \
    src/lamepaste.cpp \
    -o lamepaste \
    $(pkg-config --cflags --libs sqlite3)
```

Verify the executable:

```bash
./lamepaste --version
```

Expected output:

```text
lamepaste 2.0.7 (C++17)
```

---

## Installation

Install locally:

```bash
mkdir -p ~/.local/bin

install -m 0755 lamepaste ~/.local/bin/lamepaste
```

Verify:

```bash
lamepaste --version
```

Make sure `~/.local/bin` is included in your PATH.

---

## Usage

### 1. Capture command output

The primary purpose of LamePaste is simple:

```bash
command | lamepaste
```

Example:

```bash
ls -lah /home | lamepaste
```

LamePaste will:

1. Read the incoming data.
2. Display live capture progress when stderr is connected to a terminal.
3. Save the exact input bytes to SQLite history.
4. Attempt to copy the captured data to the desktop clipboard.
5. Report the resulting history entry ID.

The progress display uses stderr, keeping captured data and command output separate.

### 2. Capture without clipboard access

```bash
command | lamepaste --no-clipboard
```

Useful for automated scripts and situations where clipboard access is unavailable.

### 3. View capture history

```bash
lamepaste --history
```

Display the newest 50 entries:

```bash
lamepaste --history 50
```

The default history limit is 20 entries.

Each history entry includes:

- Unique ID
- Date and time
- Original byte count
- Short content preview

### 4. Show a previous capture

```bash
lamepaste --show 12
```

This writes the original bytes directly to standard output.

For example:

```bash
lamepaste --show 12 | less
```

Because `--show` preserves the original bytes, it can also be used to restore data into a file:

```bash
lamepaste --show 12 > recovered_output.bin
```

### 5. Restore a previous capture

```bash
lamepaste --restore 12
```

This retrieves the selected history entry, creates a new history entry, and attempts to copy the restored content to the clipboard.

Skip clipboard access:

```bash
lamepaste --restore 12 --no-clipboard
```

### 6. Null mode

Sometimes you want to consume piped input without storing anything.

Use:

```bash
command | lamepaste --null
```

Null mode:

- Consumes incoming data.
- Displays the live progress indicator when stderr is a terminal.
- Reports bytes consumed.
- Does not open SQLite.
- Does not access the clipboard.
- Does not create a history entry.

This makes it useful for testing pipelines and measuring incoming data.

---

## Command-Line Options

| Option | Description |
|---|---|
| `-h`, `--help` | Display help |
| `--version` | Display version |
| `-d`, `--db PATH` | Use a custom SQLite database |
| `--no-clipboard` | Skip clipboard operations |
| `-H`, `--history [N]` | Display recent history |
| `--show ID` | Write an entry's original bytes to stdout |
| `--restore ID` | Restore an entry and copy it to clipboard |
| `--clipboard-timeout N` | Set clipboard helper timeout |
| `--input-timeout N` | Abort when input becomes idle |
| `--null` | Consume and discard piped input |

### Timeout configuration

Clipboard timeout:

```bash
lamepaste --clipboard-timeout 60
```

The clipboard timeout defaults to 30 seconds. Its accepted range is 1–600 seconds.

Input idle timeout:

```bash
command | lamepaste --input-timeout 15
```

This aborts capture if no input arrives for 15 seconds.

The accepted range is 1–86400 seconds. Without this option, normal pipe capture waits for EOF.

---

## Database Location

By default, LamePaste stores its history here:

```text
~/.local/share/lamepaste/lamepaste.db
```

You can override the database location with the `LAMEPASTE_DB` environment variable:

```bash
export LAMEPASTE_DB="$HOME/Documents/lamepaste.db"
```

Or specify a database directly:

```bash
command | lamepaste --db /path/to/custom.db
```

The database uses SQLite and stores captured payloads as BLOB data.

**Important:** The database is not encrypted. Protect it accordingly if you capture confidential information.

---

## Progress Display

LamePaste includes an animated terminal progress indicator.

When stderr is connected to a terminal, normal pipe capture and null mode display:

- Animated Braille spinner
- Bytes received
- Average throughput
- Elapsed time

Progress is written to stderr so that captured data remains untouched on stdout.

Because a pipe generally does not expose its final input size in advance, LamePaste reports actual bytes and throughput rather than inventing a percentage or ETA.

Set `NO_COLOR` to disable progress colors:

```bash
NO_COLOR=1 command | lamepaste
```

---

## Design Philosophy

LamePaste was designed around a few simple principles:

1. **Local first:** Captured data stays on the user's machine.
2. **Preserve the bytes:** Input should not be silently modified.
3. **Keep it lightweight:** Native C++ and SQLite, without unnecessary runtime dependencies.
4. **Protect the data:** Private temporary files and restrictive database permissions.
5. **Keep stdout clean:** Progress and status messages belong on stderr.
6. **Make recovery simple:** History should be useful, accessible, and easy to restore.

---

## Project Information

| Property | Value |
|---|---|
| Project | LamePaste |
| Version | 2.0.7 |
| Language | C++17 |
| Storage | SQLite |
| Interface | Command line |
| Platform | POSIX-compatible systems |
| License | Not yet specified |

A license should be selected and included in the repository before redistribution.

---

## Author

**lamersparky**

GitHub: https://github.com/lamersparky

**Let There Be Source!**

