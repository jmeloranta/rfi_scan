# rfi_scan

A command-line tool for finding the direction of local radio-frequency interference (RFI). It turns a rotatable antenna in steps, reads the receiver's S-meter at each heading, and reports the average and peak signal strength per direction. The direction with the strongest noise points toward the source.

It works with:

- **Elecraft K4** transceiver, controlled over TCP/IP
- **Green Heron RT-21** rotator controller, controlled over a serial port (DCU-1 protocol)

Target platforms are Linux, macOS and Windows (via MSYS2/MinGW-w64).

## How it works

For each heading in the sweep, the program:

1. Commands the rotator to the heading and polls its position until it is within 1 degree of the target (up to about 60 seconds).
2. Waits 5 seconds for the antenna to settle.
3. Takes the requested number of high-resolution S-meter readings from the K4 (`SMH;`), 100 ms apart.
4. Records the average and maximum reading in dBm.

When the sweep finishes, it prints a summary table and saves the results to a CSV file.

## Requirements

- A C compiler (GCC or Clang) and `make`
- [libserialport](https://sigrok.org/wiki/Libserialport) and `pkg-config`
- Network access from the computer to the K4, and a serial connection to the RT-21

### Installing dependencies

| Platform | Command |
|---|---|
| Debian / Ubuntu | `sudo apt install build-essential libserialport-dev pkg-config` |
| Fedora | `sudo dnf install gcc make libserialport-devel pkgconf` |
| Arch | `sudo pacman -S base-devel libserialport` |
| macOS (Homebrew) | `brew install libserialport pkg-config` |
| Windows (MSYS2) | In a **UCRT64** shell: `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make mingw-w64-ucrt-x86_64-libserialport mingw-w64-ucrt-x86_64-pkg-config` |

## Building

Linux and macOS:

```sh
make
```

Windows (MSYS2 UCRT64 shell):

```sh
mingw32-make
```

This produces `rfi_scan` (or `rfi_scan.exe` on Windows).

Optional, on Linux and macOS:

```sh
sudo make install    # installs to /usr/local/bin (override with PREFIX=...)
sudo make uninstall
make clean
```

## Radio and rotator setup

**Elecraft K4**

- Connect the K4 to your network and note its IP address.
- The default TCP control port is `9200`.
- The program sends `K41;` (extended mode) and `AI0;` (disable automatic status messages) when it connects. Tune the K4 to the frequency and mode you want to scan before you start; the program does not change either.

**Green Heron RT-21**

- Connect it to the computer with a serial or USB-serial adapter.
- The program uses **4800 baud, 8N1, no flow control**, so set the controller to match.
- Serial port names:
  - Linux: `/dev/ttyUSB0`, `/dev/ttyACM0`, ...
  - macOS: `/dev/cu.usbserial-XXXX`
  - Windows: `COM3`, ...

## Usage

Run the program and answer the prompts:

```
$ ./rfi_scan
Enter Elecraft K4 IP address (e.g., 192.168.1.50): 192.168.1.50
Enter Elecraft K4 TCP port (default 9200): 9200
Enter Green Heron RT-21 serial port (e.g., /dev/ttyUSB0, /dev/cu.usbserial-XXXX, COM3): /dev/ttyUSB0
Enter output CSV filename (e.g., rfi_scan.csv): rfi_scan.csv
Enter starting antenna direction (degrees, 0-359): 0
Enter step length (degrees): 15
Enter ending antenna direction (degrees, 0-359): 345
Enter number of S-meter samples per heading: 20
```

| Prompt | Notes |
|---|---|
| K4 IP address | A dotted IPv4 address or a hostname. |
| K4 TCP port | Enter `9200` unless you changed it on the K4. |
| RT-21 serial port | Device name as listed above. |
| CSV filename | Overwritten if it already exists. No spaces allowed. |
| Start / end direction | Whole degrees, 0-359. |
| Step length | Whole degrees, greater than 0. |
| Samples per heading | Greater than 0. More samples give a steadier average but a slower scan. |

### Wrap-around past North

If the end direction is smaller than the start direction, the sweep goes clockwise through North. For example, start `315` and end `45` scans 315, 330, ..., 360 (shown as 000), ..., 45.

### Example output

```
Starting RFI Sweep...
Turning to 000 deg... Avg:  -97.40 dBm | Max:  -95.10 dBm
Turning to 015 deg... Avg:  -96.85 dBm | Max:  -94.30 dBm
...

=============================================================
                    RFI DIRECTIONAL SCAN
=============================================================
  Direction (Deg)  |  Avg Signal (dBm)  |  Max Signal (dBm)
-------------------+--------------------+--------------------
       000         |       -97.40       |       -95.10
       015         |       -96.85       |       -94.30
...
=============================================================
Saved CSV data to: rfi_scan.csv
```

(The numbers above are illustrative.)

## CSV format

```
Direction_Deg,Avg_Signal_dBm,Max_Signal_dBm
0,-97.40,-95.10
15,-96.85,-94.30
```

If no valid S-meter readings could be obtained at a heading, that row contains `ERROR,ERROR` in place of the two signal columns.

## Timing

A scan takes roughly the following per heading: rotator travel time, plus 5 s settling, plus `samples x 0.1 s` for readings. A full 360-degree sweep in 15-degree steps (24 headings) therefore takes at least several minutes. The timing constants are `#define`s at the top of `rfi_scan.c` if you want to tune them.

| Constant | Default | Meaning |
|---|---|---|
| `ROTOR_DELAY` | 5 s | Settling time after the rotator arrives |
| `RADIO_DELAY` | 0.5 s | Interval between rotator position polls |
| `RADIO_TIMEOUT` | 120 polls | Maximum wait for the rotator (about 60 s) |
| `SAMPLE_DELAY` | 100 ms | Delay between S-meter readings |

## Troubleshooting

**"Error connecting to Elecraft K4 over TCP/IP"**
Check the IP address and port, that the K4 is powered on and reachable (try `ping`), and that nothing else is holding the K4's control connection.

**"Error opening RT-21 serial port"**
Check the device name and that no other program is using the port. On Linux you may need to be in the `dialout` group (`sudo usermod -aG dialout $USER`, then log out and back in).

**"Warning: Rotor timed out reaching N deg."**
The RT-21 did not report a position within 1 degree of the target in about 60 seconds. Check the baud rate, cabling and that the rotator is not obstructed. The scan continues with the next heading.

**"Read Error" at a heading**
No valid S-meter reply arrived from the K4. Check the network connection.

**Build fails with "libserialport.h: No such file or directory"**
Install libserialport and `pkg-config` (see Requirements). On macOS, make sure Homebrew's prefix is visible to `pkg-config`.

**Build fails with undefined `WSAStartup` / socket functions on Windows**
Build from an MSYS2 UCRT64 shell with `mingw32-make`; the Makefile adds `-lws2_32` automatically.

## Protocol reference

K4 commands used: `K41;`, `AI0;`, `SMH;`

RT-21 (DCU-1 protocol) commands used: `AP1xxx;` (set target azimuth), `AM1;` (start rotation), `AI1;` (read current azimuth)

## Files

| File | Purpose |
|---|---|
| `rfi_scan.c` | Program source |
| `Makefile` | Cross-platform build script |
| `README.md` | This file |
