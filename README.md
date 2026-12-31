# XTun

XTun is an experimental encrypted IPv4 tunnel built on xnet2lua. Packet
processing is implemented in C, with plain-text CFG configuration. Windows
uses Wintun, Linux uses TUN and macOS uses utun. XTun uses its own protocol over DTLS; it does
not interoperate with WireGuard.

## Current scope

- Windows 10/11 x64, Linux x64 and macOS CLI/desktop GUI support, one adapter per process and up to 16 clients per server.
- IPv4 full tunneling and optional DNS on Windows and macOS clients.
  Windows defaults to full routing and macOS defaults to split routing.
- DTLS 1.2 restricted to ECDHE-PSK with ChaCha20-Poly1305 and X25519.
- A unique, random 32-byte PSK and a matching identity (default `xtun_client`).
- Automatically negotiated inner MTU, authenticated parameter exchange, bounded receive and
  transmit queues, IPv4 checksum/length and source/destination authorization.
- Normal-exit cleanup, idle detection, full-handshake session renewal.
- A no-adapter `--probe` mode for testing the actual secure UDP transport.
- Bounded, unordered DATA recovery using batched NACKs (enabled by default;
  disable with `arq=0`).

The initial command-line version requires administrator/root access to create
adapters and routes. Service installation, automatic crash recovery, IPv6
and seamless endpoint migration are not implemented.
The UDP address API currently accepts numeric IPv4 addresses only.

## Build

Make defaults to 8 parallel jobs; use `make -jN` to override. `build.bat`
also defaults to 8 compiler workers; use `build.bat -jN` to override.
Both builds clear their disposable build directory after all requested targets
succeed, including old logs and temporary test files. Store files you want to
keep outside `build/`. Failed builds retain intermediates for diagnosis. Final
programs, debug symbols and distribution files in `bin/` are retained.

```sh
git clone --recursive https://github.com/1dao/xtun.git
cd xtun
make -j8
make test
```

On Windows use MinGW-w64 GCC and `mingw32-make`. On Linux use GCC and GNU Make.
On macOS install Xcode Command Line Tools and run `make all test` for the
command-line program and `make gui` (alias `make xui`) for the desktop client.
The macOS device test uses a datagram socket pair and requires no administrator
privileges. The desktop client links the prebuilt
`3rd/xui/bin/libxui_window.a` with AppKit and Metal; no extra packages are needed.

Linux and macOS can run either peer. For a shared client configuration, set
`full_tunnel=false`, omit `dns` and list any remote IPv4 networks in `routes`.
Run these commands from the directory containing your configured `client.cfg`:

```sh
./bin/xtun client --check
sudo ./bin/xtun client
```

Use `sudo ./bin/xtun server --foreground` with a trusted `server.cfg` on the
other host. macOS allocates the actual `utunN` name dynamically and prints it
on stderr. The configured `name` is only a label there. Check the selected
interface with `route -n get 10.77.0.1` (substitute the peer address), ping
the peer and verify the route disappears after Ctrl+C. Linux gateway hook
examples use Linux-specific commands and must be omitted on macOS.

Alternatively, on Windows with Visual Studio C++ x64 Build Tools installed:

```bat
build.bat
build.bat xui
build.bat console
build.bat test
build.bat debug test
```

By default this builds both the console program and the self-contained GUI.
`xui` (alias `gui`) or `console` selects one, and `test` builds both and runs the C tests.
This uses MSVC, compiling core, mbedTLS and the GUI libraries
from source and statically linking the C runtime (`/MT`, or `/MTd` in debug).
The release executable needs no Visual C++ runtime installation. Intermediate
files go under `build/msvc/`; outputs are `bin/xtun.exe` and `bin/xtun_xui.exe`.
The GUI can also use the MinGW build described below. Windows system DLLs
are still required; the signed Wintun DLL is embedded in both executables.

The CFG reader and mbedTLS are compiled from `core/`; no Lua runtime or
system TLS library is needed. The output is `bin/xtun.exe` or `bin/xtun`.
The DTLS wrapper is owned by XTun in `src/xdtls.c` and `src/xdtls.h`;
`core/` supplies the unchanged xnet2lua networking and third-party libraries.
`XNET_ROOT=/path/to/xnet2lua` can select a different core checkout.
Windows, Linux and macOS object directories are separate, allowing WSL and
Windows builds in the same checkout.

Windows builds automatically obtain the official signed x64 Wintun 0.14.1 DLL
using `tools/get_wintun.ps1`, verifying the pinned archive/DLL SHA-256 and
Authenticode signature. The official prebuilt DLL and license are stored in
`3rd/dll/` and embedded as resources in both executables. The DLL is ignored
by Git; the download script and distribution license are committed with the
project. Network access is only needed if the prebuilt files are missing.
The build also copies the distribution license to `bin/wintun-LICENSE.txt`.

You do not need to ship a separate `wintun.dll`. When opening a tunnel, XTun
extracts its embedded DLL into a fresh `xtun-wintun-*` directory under the
Windows temporary directory and loads it by absolute path. It does not load
an adjacent or working-directory DLL. The extracted file is checked against
the embedded bytes and locked against replacement until unloading. Normal
shutdown removes the DLL and directory; a crash may leave temporary files.
Administrator access is still required to create the adapter. Retain the
Wintun distribution license (`bin/wintun-LICENSE.txt`) when distributing XTun.

## Windows desktop client

The Windows desktop client uses the xui C library. To build it with MinGW-w64:

```powershell
git submodule update --init --recursive
mingw32-make -j8 xui
```

The build links `3rd/xui` statically and embeds the window layout. The tunnel engine, core networking and mbedTLS are linked directly into
`xtun_xui.exe`; it does not require `xtun.exe`. Connections run in a hidden copy
of the GUI executable, preserving pipe-based logging, graceful shutdown and
cleanup when the parent exits. No additional window is opened for the worker.
The client reads the Windows app color mode at startup. Use Ctrl+N to create a
profile, Ctrl+E to edit the selected profile and Ctrl+L to toggle the log.
Profile changes are available while disconnected. Scrolling up pauses log
following. Check the follow option to jump back to the latest messages.

Run `bin\xtun_xui.exe --smoke` to test startup with a sample profile without connecting.

`make` still builds the separate console program (`xtun.exe` on Windows,
`xtun` on Linux and macOS). Use `mingw32-make all gui` to build both Windows
programs, or `make all gui` on macOS to build the console program and desktop
client together.

The GUI requests administrator privileges automatically through its embedded
manifest. Launching it normally displays the Windows UAC prompt when elevation
is needed; approval (or administrator credentials) is still required. Workers
inherit the elevated token. Windows may block elevation-requiring programs in
the registry Run startup list; this does not provide silent startup elevation.
The standalone console program retains its normal execution level.

Launch the GUI from the directory where you keep `client.cfg`. For example,
run this from the project root in PowerShell:

```powershell
Start-Process .\bin\xtun_xui.exe -Verb RunAs -WorkingDirectory (Get-Location).Path
```

Use **+** beside the profile list to add a tagged connection to that
`client.cfg`. The first save creates the file if needed. Removing a
connection deletes its tagged fields. A top-level shared `psk` remains in the CFG.

Select a profile to view its routing mode and tunnel addresses. Only one
profile runs at a time. When switching profiles, the current client exits
before the next starts. While a client is active, closing the window hides it
to the system tray and keeps the tunnel running. Click the tray icon to restore
the window, or right-click it for **Show window** and **Exit**. Exit asks the
client to stop normally and waits for network cleanup before closing the GUI.
Closing an idle window exits normally. If the tray icon cannot be created,
closing the window stops the client and exits instead. A background client
error restores the window and opens the log. Expand the log
panel to see or copy recent client messages.

Tunnel details show upload and download rates, updated once per second while
connected. These count inner IP traffic, excluding outer UDP/DTLS overhead,
and continue updating while the window is hidden in the tray.

Enable **Start at sign-in** above the connection button to open the GUI automatically when
the current Windows user signs in. This uses the current user's Run registry
entry (`xtun-gui`) and remembers the configuration working directory used when
enabled. Disable the checkbox to remove the entry. Startup opens the interface;
it does not connect automatically or elevate privileges. Connecting still
requires running XTun as administrator. Re-enable the option after moving the
executable or configuration directory.

## macOS desktop client

The macOS desktop client uses the same xui layout (`ui/xtun.layout.json`) and
shared controller as the Windows client, with native AppKit dialogs, menus,
status item and Objective-C ARC host integration. Build it with:

```sh
git submodule update --init --recursive
make gui
```

The output is `bin/xtun_xui`; the layout is embedded at build time and the
tunnel engine, core networking and mbedTLS are linked directly into the
executable. Connections run in a hidden copy of the same executable, preserving
pipe-based logging and graceful worker shutdown. Run
`./bin/xtun_xui --smoke` to test startup with a sample profile without
connecting.

The client reads the macOS appearance at startup. Use Command+N to create a
profile, Command+E to edit the selected profile and Command+L to toggle the log.
Profile changes are available while disconnected. Scrolling up pauses log
following. Check the follow option to jump back to the latest messages.

macOS creates `utun` devices and routes only as root. Launch the GUI as root
from the directory containing `client.cfg`, for example:

```sh
sudo ./bin/xtun_xui
```

Without root the window still opens for viewing and profile management, but
connecting is disabled and the status area asks you to run as administrator.
For full IPv4 routing in the macOS editor, set `full_tunnel=true`, remove
`routes` and optionally set `dns=1.1.1.1`. In a tagged file, prefix both
keys with the profile tag. Split routing is the default. Keep `client.cfg` in a
directory writable by your user; when started with `sudo`, the GUI preserves an
existing file's owner and creates a new file owned by
the directory owner. Saved profiles use mode `0600` to protect the PSK.

Use **+** beside the profile list to add a connection to that `client.cfg`. The
editor provides a native multiline CFG field; do not add a tag prefix or `label`
inside it. The first save creates the file if needed. Removing a connection
asks for confirmation and deletes its tagged fields; a top-level shared `psk`
remains in the CFG. In **Start at sign-in** (`开机启动`) the GUI writes
`~/Library/LaunchAgents/com.xtun.gui.plist` with `RunAtLoad` and the current
executable, configuration directory and `--autostart` argument. When launched
with `sudo`, it manages the invoking user's (`SUDO_USER`) LaunchAgent. Disable
the checkbox to remove the plist. Startup opens the interface without
connecting automatically or elevating privileges; connecting still requires
starting the GUI as root. Re-enable after moving the executable or
configuration directory, and sign in again for the new agent to load.

Selecting a profile shows its routing mode and tunnel addresses. Only one
profile runs at a time; switching stops the current worker before starting the
next. While a client is active, closing the window hides it and keeps the
tunnel running. The menu bar status item restores the window on left-click;
right-click (or Control-click) opens **Show window** (`显示窗口`) and
**Exit** (`退出`). Quitting, the application menu and Dock reopen are also
handled: exit asks the worker to stop normally and waits for network cleanup
before terminating the GUI. Closing an idle window exits normally. If the
status item cannot be created, closing the window stops the client and exits.
A background client error restores the window and opens the log; expand the log
panel to view or copy recent messages. Upload/download rates count inner IP
traffic and continue updating while the window is hidden.

## Configure and run

XTun always reads configuration from the current working directory. The
server reads `server.cfg`; the CLI and GUI clients read `client.cfg`.
The project root includes a starter `server.cfg` on UDP port 52230. To
try the example pair instead, use the examples directory as the working
directory on both sides:

```sh
cd examples
../bin/xtun keygen
# Paste the same generated value into psk= in client.cfg and server.cfg.
../bin/xtun client --check
../bin/xtun server --check
```

Set `psk` to the same random 32-byte key, encoded as 64 hexadecimal
characters, on both ends. `xtun keygen` prints a fresh key. In a tagged
client CFG, `work.psk` overrides the top-level `psk` for the work tag.
Use separate keys for different clients. Restrict access to CFG files that
contain keys (for example, `chmod 600 server.cfg` on Linux), and keep their
real values out of Git. The repository templates intentionally leave
`psk=` empty.

Edit `examples/client.cfg` to set the server's reachable IPv4 address. The
example addresses are documentation/test networks. Configure the matching
addresses, identity and key on both hosts. Use one unquoted `key=value` per line, with `#` for comments and commas
between CIDRs. XTun uses the core CFG reader, which also checks same-name
environment variables for settings omitted from the file. Convert existing
Lua tables to CFG before starting the new binary.

A client CFG can contain several connections. Prefix each connection's fields with its tag
and a dot, for example `work.endpoint=192.0.2.2`. A tag is case-sensitive
and contains up to 31 ASCII letters, digits, underscores or hyphens,
with no leading hyphen. An optional `work.label` is the name shown in the
GUI. Save Unicode labels as UTF-8 without a BOM. If `tags` is omitted, the CLI
and GUI discover groups from assignment-key prefixes in first-occurrence order.
An explicit `tags=work,personal` overrides discovery and defines selection/order.
Dots in values (such as IPv4 addresses) and commented fields do not define groups.

Save the tagged configuration as `client.cfg` in your working directory:

```sh
../bin/xtun client --tag work --check
../bin/xtun client --tag work
```

When the file lists multiple tags, choose one with `--tag`. A file with one
tag uses that tag by default. An untagged client CFG is still supported by
the CLI. Server CFG files remain untagged.

Start the server first, then the client, from an elevated/root terminal:

```sh
../bin/xtun server
../bin/xtun client
```

After `READY`, ping the peer tunnel IP. In split mode, only configured routes
are installed. Ctrl+C performs cleanup.

### Multiple clients on one server

Set these fields in server.cfg, keeping the existing port, identity and PSK.

```ini
address=10.77.0.1
peer_address=10.77.0.2,10.77.0.3
```

Set client A's address to 10.77.0.2 and client B's to 10.77.0.3.
Both use peer_address=10.77.0.1 and the same endpoint and credentials.
Only use this mode with mutually trusted devices. Anyone holding the shared
PSK can claim any free listed IP. An occupied IP stays reserved until the
session closes or expires. Each session accepts only its claimed source IP.

The server installs one /32 per listed IP on the shared adapter. With two
or more addresses, MTU is fixed at 1280 and extra server-side routes are
rejected. For Internet access, include each client IP in forwarding and NAT
rules, including cleanup hooks. ARQ is negotiated separately per connection
and allocates roughly 46 MiB per enabled session. Run
`sudo python3 tests/multi_linux.py` to test isolated TUN devices on Linux.

### Single-client LAN routing

For LAN-to-LAN access, for example `192.168.1.0/24` behind the client and
`10.10.0.0/16` behind the server, set `full_tunnel=false`,
`local_networks=192.168.1.0/24` and `routes=10.10.0.0/16` on the client;
set `local_networks=10.10.0.0/16` and `routes=192.168.1.0/24` on the server.
Enable OS IPv4 forwarding and permit firewall forwarding on both XTun machines.
On each LAN gateway, route the opposite LAN through the local XTun machine's
LAN IP. Use non-overlapping LAN and tunnel networks. These system settings
are not installed by XTun. See `xtun --help` for paired configuration examples.

- `routes`: networks reachable through the peer, also authorized remote packet
  sources. The peer tunnel address is automatically included as a /32.
- `local_networks`: authorization for additional networks behind either
  peer. It does **not** install routes, enable kernel forwarding, or
  configure NAT. The local tunnel address is automatically included.

- `name`: an unused interface name, at most 15 ASCII letters/digits/`_`/`-`.
- `bind`, `bind_port`: outer UDP bind address/port. A server defaults to `port`;
  a client defaults to an ephemeral port.
- `session_seconds`: full-handshake renewal interval, 30..86400, default 3600.
- `run_seconds`: optional bounded runtime, default 0 (until interrupted).
- `mtu`: inner MTU ceiling, `0` (automatic, default) or `1280..1400`.
  For a tagged client use `work.mtu=0` with the actual tag. After DTLS
  handshaking, each end subtracts the 8-byte tunnel header (and reserves another
  2 bytes if offering ARQ) from its actual
  maximum DTLS payload and applies this ceiling. Both ends confirm the smaller
  offer before enabling data and updating their adapters. `MTU_OFFER` and
  `READY` log the calculation and selected value. Use `mtu=1280` to retain the
  previous inner packet size. This is capacity negotiation, not path MTU discovery.
- `identity`: defaults to `xtun_client` on both ends when omitted. Explicit
  values override the default and must match between peers; empty values are invalid.
- `name`: local adapter name, defaults to `xtun0` when omitted.
- `arq`: `1` (default) or `0`. Both peers offer recovery by default; set
  `arq=0` on either peer to negotiate ordinary DATA without recovery. Tagged
  clients use e.g. `work.arq=0`. An older binary that does not recognize the
  ARQ capability must be upgraded or the updated peer must set `arq=0`.
  Start with `mtu=1280` when comparing performance.
  ARQ receivers buffer out-of-order IP packets and deliver them to the virtual
  adapter in sequence after gaps are repaired. Buffered packets are not requested
  again. The receive ring holds at most 8192 packets (about 10.94 MiB of additional
  payload storage per session). An unrepaired gap is skipped after the existing
  5000 ms recovery deadline, or when it must leave the bounded window; later
  arrivals for skipped sequences are discarded. Adapter write backpressure is
  retried within the same deadline. This ordering is tunnel-wide, so a gap can
  temporarily delay other flows. ARQ_STATS reports order_buffered, order_waits,
  and order_skips for pending packets, out-of-order arrivals, and skipped gaps.
  A repair request whose cache slot contains a newer packet also emits
  `ARQ_CACHE_MISS reason=overwritten` (with a side field), even when arq_log=0.
  It includes requested/current slot sequences, newest sequence, window size,
  and the cumulative overwrite count. Reports are limited to one per second;
  an empty slot or an expired matching packet is not classified as overwritten.
- `arq_log`: `0` (default) or `1`. Enable on both ends for short diagnostics;
  tagged clients use e.g. `work.arq_log=1`. This is independent of `stats_interval`.
  `ARQ_EVENT` lines include wall-clock seconds, monotonic milliseconds, direction
  and a local session identifier. Events trace gap detection/filling/expiry,
  timer start/expiry/rearm/cancellation, NACK send/receive, queued/sent/skipped
  repairs, watermark exchange and session clearing. `gap_detect` reports the
  missing range; NACK previews show at most 16 sequence numbers with an omitted
  count. `repair_skip` explains cooldown, retry limits, budget and cache misses.
  No keys or packet contents are logged. Logging can affect timing, so disable
  it for throughput comparisons. A `gap_filled` event may still be a late original;
  correlate sequence numbers with the sender's `repair_sent` events when debugging.
- GUI file logging is off by default. Set `client_log=1` in the
  profile editor or `work.client_log=1` in `client.cfg` for the tag `work`,
  then reconnect. The Windows and macOS GUIs append timestamped worker output
  and traffic counters to `client.log` beside `client.cfg`. At 16 MiB it
  replaces `client.log.bak` with the previous log. Periodic counters stay out
  of the GUI log view.
- `stats_interval` sets the seconds between `LIVE_STATS` reports. Zero (default)
  selects one second when GUI file logging is enabled and disables periodic reports otherwise.
  Diagnostics include `dtls_write_pending`, DTLS receive slots used/free,
  `udp_read_paused`, `udp_write_waiting`, read/write callback counts and ages,
  read pause/resume counts, receive syscall counts and budget yields. Callback
  ages are monotonic milliseconds since the last callback (`-1` means never).
  These describe application event state, not packets pending in the kernel.
  Set to 1 on both ends for diagnostics; for a tagged client use
  `work.stats_interval=1` with the actual tag. Counters are cumulative.
  `unix` is the wall-clock timestamp and `elapsed_ms` is monotonic elapsed
  time. `udp_tx`/`udp_rx` count outer UDP datagrams; `tun_tx_bytes` is
  written to the adapter and `tun_rx_bytes` is read from it and sent.
  `win_oversize` counts Windows adapter read drops, and
  `win_ring_full`/`win_write_err` split injection failures. A full adapter
  read queue leaves the backlog in the Wintun ring instead of dropping it.
  `ARQ_STATS` reports feedback packets, requested sequence numbers, actual
  retransmissions, duplicates, expiry, cache misses and budget suppression.
  `gap_filled` means arrival after requesting a missing packet; a late original
  can also fill that gap, so it does not by itself prove a retransmission helped.

On Linux and macOS, optional server settings `PostUp` and `PostDown` run trusted shell
commands with the server's privileges. `PostUp` runs after the TUN interface
is configured and before the session loop. A failed `PostUp` aborts startup
and attempts `PostDown`. On normal shutdown, `PostDown` runs before adapter
removal. Use cleanup commands that can handle partial setup. `--check` and
`--probe` do not run hooks. A forced kill cannot run cleanup.

Use the commented, scoped iptables example in the root `server.cfg` or
your own firewall rules. The example is idempotent: `PostUp` checks before
adding and `PostDown` removes every copy, so restarts do not accumulate
duplicate rules. Hooks run through `/bin/sh`, and `PostUp` enables
shell error checking. `PostDown` reports its shell exit status, so a cleanup
script that tries several operations should return failure if any fail.
IPv4 forwarding is still a system setting. The Linux integration test
demonstrates these operations inside isolated network namespaces.

Windows clients default to `full_tunnel=true`. macOS clients opt in with the
same setting. Omit `routes` for this mode. Linux clients
and all servers only support `false`. Keep `bind` unset or set to `0.0.0.0`. On the Linux server
set `local_networks=0.0.0.0/0` to authorize forwarding to arbitrary
IPv4 destinations and receiving their replies. Configure Linux IP forwarding
and NAT (or return routing) separately. The server still authorizes the
client's tunnel source address through `routes` and the automatic peer /32.

After peer authentication, the client preserves the server's original path
with a host route when needed and installs two /1 routes on Wintun or utun.
Existing more-specific routes, including local subnets, can still take
precedence. On macOS, optional `dns=1.1.1.1` registers a temporary resolver
after checking that its IPv4 address routes through utun. Check `scutil --dns`
and `route -n get 1.1.1.1` while connected. Check that the endpoint still
uses the original interface and verify cleanup after disconnecting.
On Windows, the same setting selects one IPv4 DNS server on
the Wintun adapter (Windows 10 build 19041 or later). Choose a DNS address
routed through Wintun. The adapter and its DNS settings are removed on normal
exit, and startup failures roll back routes created by XTun. IPv6 and
DNS policy on other interfaces are outside this mode; it does not enforce
exclusive DNS or provide a kill switch. Restart after changing uplinks.

## Test

`make test` covers real UDP loopback, forced-suite DTLS interoperability,
handshake loss/timeouts, wrong keys/identities, replay/tampering, reordering,
send backpressure, receive bounds, IPv4 validation and address authorization.
It also runs ARQ tests through real DTLS records: feedback/repair loss,
exponential timers, expiry, deduplication, and 70,000 messages across 16-bit rollover.
`python3 tests/config_test.py` checks CLI and configuration rejection paths
without modifying the network.
`python3 tests/mtu_test.py` checks automatic/unequal MTU ceilings and READY
retries under deliberate packet loss over loopback UDP, without adapters/routes.

On Linux as root, with `iproute2`, `nftables`, `ping` and Python 3 installed:

```sh
python3 tests/integration_linux.py
# Optional: real TUN forwarding with ARQ and bidirectional injected 3% loss.
XTUN_TEST_ARQ=1 python3 tests/integration_linux.py
# Also validate gap/timer event logs under injected loss.
XTUN_TEST_ARQ=1 XTUN_TEST_ARQ_LOG=1 python3 tests/integration_linux.py
```

It creates three temporary network namespaces, tests TUN ICMP, forwarding,
NAT, IPv4 fragmentation, a 2 MiB TCP SHA-256 transfer, UDP echo and session
renewal, then verifies adapter/route cleanup. Host routes and firewall policy
remain unchanged. This test is not a throughput benchmark.

On Windows with an Arch Linux WSL distribution already built:

```powershell
pwsh -File tests/probe_windows.ps1
```

This tests Windows-to-Linux secure UDP without creating a Windows adapter.
It is separate from a real, elevated Wintun acceptance test.

For a sustained test after the real tunnel is running, `tests/soak.py` provides
a Linux transfer service and a Windows client monitor. Use a dedicated test
directory on each host:

```sh
python3 tests/soak.py serve --work /path/to/test-directory --pid SERVER_XTUN_PID
```

```powershell
python tests/soak.py client --attach-pid CLIENT_XTUN_PID --work build/soak --seconds 1800
```

The service binds only the tunnel address (default `10.77.0.1`), using TCP 9001
and UDP 9002. It repeatedly transfers 64 MiB files in both directions and
checks SHA-256 after each complete file. Independent 1000-byte UDP echo probes
measure round-trip delay and five-second non-return counts. CPU and RSS are
sampled every five seconds; CPU percentages use one logical CPU = 100%.
Results are written as JSON/JSONL in the client test directory. A partial file
at the time limit is not counted as a complete, verified transfer.
UDP event logs separate send/receive errors, five-second timeouts, late echoes,
duplicates and unknown IDs. `integrity_passed` reports file correctness;
`status=completed` does not assert an acceptable UDP loss or throughput level.
Record concurrent traffic (for example SSH proxy video playback) separately;
shared-link results are not an isolated tunnel bandwidth benchmark.
On exit, `STATS` separates DTLS input overflow, transmit queue, peer/frame/IP
validation, adapter write and device drops. `UDP_STATS` reports socket-level
oversize/errors and send backpressure separately; neither includes kernel or
WAN drops that occur before the application receives a datagram.

Attach mode leaves the existing client running. The operator must stop that
client normally, stop the server/test services, and remove test data and
temporary network resources after collecting results. UDP non-return includes
either direction and application queues; it is not one-way WAN packet loss.

## Protocol and operational limits

DTLS authenticates and encrypts the complete application message. Its record
sequence numbers, nonce construction, replay window and handshake retransmits
are managed by mbedTLS. There is no custom encryption. DATA recovery is disabled
by default and remains best effort when enabled. Inner TCP retains its own
reliable delivery; ARQ does not guarantee prevention of TCP congestion responses.

Each application message has an 8-byte header: version (u8, currently 1), type
(u8), reserved flags (u16, zero), payload length (u32, big endian). Types are
READY=1, DATA=2, PING=3, PONG=4 and CLOSE=5. DATA contains exactly one IPv4
packet. READY carries the sender and expected peer IPv4 addresses (u32 each,
network order), local MTU offer (u16), confirmed MTU (u16, initially zero),
MTU negotiation version (u8, currently 1), ARQ offer (u8, 0/1), ARQ confirmation
(u8, 0/1), and one zero byte: 16 bytes total. ARQ is selected only if both offer it.
The confirmed MTU must equal the smaller of the two offers. DATA is enabled
only after receiving the peer's confirmation; READY is retried until then.
Both ends must be updated: the older 12-byte READY format is rejected.
PING/PONG carry eight
opaque bytes; CLOSE has no payload. Control messages and unknown versions
never reach the virtual adapter.

When ARQ is enabled, ARQ_DATA=6 contains a big-endian 16-bit sequence followed
by one IPv4 packet; ARQ_NACK=7 contains up to 512 missing 16-bit sequences;
ARQ_MARK=8 contains only the last successfully sent DATA sequence (16 bits).
Each direction starts at 1, wraps through zero, and keeps its own sequence space.
Repairs reuse the original application sequence but are encrypted into a fresh
DTLS record. There are no positive ACKs; the receiver buffers data for bounded
in-order delivery to the adapter.

The receiver gives each new gap a 5 ms reordering grace period before its first
NACK. Each missing sequence then independently backs off through 20, 50, 100
and 200 ms between requests, repeating at 200 ms until receipt, expiry or window
eviction. Intervals start at successful feedback writes, not queue insertion.
RTT samples, new gaps and repair of other gaps do not reset this progress.
The sender still ignores requests inside its repair cooldown and never
schedules an automatic repair from a stale NACK.
Only due sequences are batched, with at least 5 ms between feedback packets.
A single timer tracks the earliest per-gap deadline, so new gaps do not inherit
an older gap's long backoff. The gap-free path does not scan the receive window.
An empty missing set cancels the timer. Queued feedback is refreshed before
encryption without bypassing a newer gap's grace period; an outstanding DTLS write
is always retried unchanged. Each sender advertises its watermark every 200 ms
while it has sent DATA within the last five seconds, repeating unchanged watermarks
to expose tail loss; idle connections stop advertising after that period.

Recovery uses a fixed 8192-packet cache/window and a five-second eligibility
limit, whichever is exhausted first. Only successfully sent originals enter
the cache. Each packet can be repaired up to 32 times within that lifetime,
so legitimate requests can still recover data after the first three repairs fail.
The existing byte budget, queue bounds and cooldown still limit actual repairs.
The cooldown between
successful repairs uses 1.5 times the larger of the latest and smoothed PONG RTT,
clamped to 20–500 ms; it defaults to 100 ms before an RTT sample is available.
The first PING is queued immediately after session activation. With ARQ enabled,
PING samples RTT every second while either direction has carried payload data
within the last five seconds; idle tunnels retain the 20-second keepalive interval.
Control traffic does not extend the active sampling period.
Repairs overtake unsent DATA while preserving original and repair FIFO order;
an outstanding DTLS write is always completed unchanged. Requests blocked by
the local byte budget or queue are retained and retried when resources permit,
within the same cache/window and expiry limits. Repairs use a time-refilled byte
token bucket. Once per second, its refill rate is updated to 25% of the original
plaintext message rate measured over the preceding interval, with a minimum
of 16 maximum MTUs per second (22,400 B/s). This recovery floor continues when
original traffic stalls. The bucket starts with four maximum MTUs and holds at
most 128 maximum MTUs (179,200 bytes), so idle credit cannot grow without bound.
Successful original sends update the rate measurement but do not directly mint
tokens. The recovery floor may exceed 25% at low original rates. Control and
DTLS/UDP/IP overhead are additional. ARQ_STATS includes repair_credit (bytes)
and repair_rate_Bps. Memory remains bounded by the existing fixed ARQ rings.
`ARQ_STATS` reports deferred repair wait counts in disjoint millisecond ranges
0–10, 11–50, 51–100, 101–250, 251–500 and over 500, plus `defer_wait_sum_ms`.
These cumulative counts cover deferred requests that successfully entered the
send queue and sum to `deferred_queued`; divide the wait sum by that count for
the mean. They exclude requests abandoned while waiting, which are counted by
`deferred_expired`, and exclude time spent in the send queue or network.
Out-of-window/ambiguous jumps cause a session reset; 16-bit serial comparison
still requires an active sequence span below half the sequence space and cannot
provide arbitrary-blackout reliability. Sequence/feedback state is cleared on
session renewal. This is optional loss recovery, not a replacement for congestion
control, path MTU discovery or application reliability. Enable only for measured
comparisons; better video playback on a particular path is not yet established.

Each configured address adds one bounded session slot and input queue.
A candidate handshake is pinned to one source tuple for up to 15 seconds.
DTLS cookies validate that tuple. Unauthenticated traffic can still occupy
free slots until timeout. A live session
does not accept a changed source tuple. Reconnection uses a fresh handshake.

Sessions renew after their configured lifetime or 2^24 sent application
records; idle sessions expire after 60 seconds. Renewal has a brief packet
loss window rather than seamless overlapping sessions. Default session
resumption and renegotiation are disabled. Secrets are cleared on teardown.

Adapter MTU starts at 1280 and changes to the confirmed value before data is
enabled. Session resets restore 1280 and the next handshake negotiates again.
Buffers have a separate fixed 1400-byte inner-packet bound. The OS handles
normal IPv4 fragmentation/DF/ICMP behavior; packets exceeding the negotiated
inner MTU are dropped and counted. The DTLS datagram budget remains 1400 bytes
(excluding outer UDP/IP headers). This does not probe the network path or
guarantee fragmentation-free delivery. Smaller-path support, probe-based MTU
increases and automatic fallback require a future path MTU implementation.

Normal cleanup removes only resources created by the process. Forced process
termination and host crashes are outside the initial recovery guarantee.
This implementation and tests do not constitute a security audit.

On Linux, `xtun server` runs as a daemon by default and appends stdout/stderr
to `server.log` in the working directory. Use `xtun server --foreground` for
debugging, systemd, or external log redirection. `--check` and `--probe` remain
in the foreground, as do Windows and macOS servers. Stop the daemon with SIGTERM for
normal route and hook cleanup. Configuration is validated before detaching;
a later startup failure is reported in `server.log` (the launcher has already exited).
