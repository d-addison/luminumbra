# Server Host Guide {#server-host-guide}

`luminumbra_server_app` is a headless authoritative simulation: no window or GPU.
It is currently a development and test tool, **not a ready-to-run public game
server**:

- the graphical client cannot join it;
- the network modes create a new world on every run and cannot reopen one;
- the TCP transport has no encryption and no password. Sessions (`--session`) are
  encrypted, but have no password either: anybody who reaches the port can join,
  and players cannot check who the host is. Run it only on a machine and network
  you trust, and do not expose its port to the internet.

## Common options

| Option | Default | Meaning |
|---|---|---|
| `--root <path>` | found from the executable | Directory holding `data/`, `res/` and `worlds/` |
| `--packages <folder>` | — | [Script packages](scripting.md) to load. Every player needs the same ones |
| `--preset <name>` | `default` | World preset from `worlds/atlas/presets` |
| `--seed <n>` | `424242` | World seed |
| `--ticks <n>` | `90` | Simulation ticks to run before exiting |
| `--systems-config <path>` | — | Alternative systems configuration |
| `--crash-dir <path>` | `LUMINUMBRA_CRASH_DIR`, else `logs/crash` | Crash report directory |

A packaged server writes worlds to the user data directory (see the
[Player Guide](@ref player-guide)) and refuses to start without
one.

## Run a world locally

```sh
luminumbra_server_app --root . --preset default --seed 1337 --ticks 900
```

`--world-id <id>` loads an existing saved world in the local (non-network) modes.

## Host over TCP

```sh
luminumbra_server_app --net-host --server-mode --host 127.0.0.1 --port 27015 \
  --clients 2 --ticks 54000
```

- `--server-mode` accepts clients joining while the world runs, paces the
  simulation at about 30 ticks per second, and frees the slot of a client that
  leaves. Without it the host waits for every expected client before running.
- The process exits after `--ticks`; the default of 90 is only about three
  seconds.
- `--clients <n>` sets the number of player slots (player ids 1 to n).
- **Listening address:** the default `--host 127.0.0.1` accepts connections from
  this computer only. To let other computers join, pass `--host 0.0.0.0` (every
  interface) or one of the server's IPv4 addresses (that interface only), and use
  your firewall to limit who can connect.
- The world is named afresh, periodic autosave is off, and it is saved when a
  run ends normally. A killed process may save nothing.

## Test client

`--net-join --host <address> --port <port> --player-id <n>` runs a headless client
that moves an avatar and checks its mirrored state. It is a test tool. The host
refuses a client whose seed, preset or systems configuration differs; see
[System configuration identity](development/system-config-identity.md).

## Other transports

- `--udp` uses GameNetworkingSockets and needs a build configured with
  `-DLUMINUMBRA_ENABLE_GNS=ON` (off by default). Client K uses port
  `--port` + K - 1, and the host accepts clients one after another.
- `--steam` needs `-DLUMINUMBRA_ENABLE_STEAM=ON` and a Steamworks SDK you supply.

## Server discovery

[Server Discovery](@ref server-discovery) describes library code and an optional
directory service. The server does not advertise itself. **Planned:** server
browsing in the game.
