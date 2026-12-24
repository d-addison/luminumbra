# LAN discovery and server directory {#server-discovery}

Discovery supplies candidate IPv4 endpoints on the local network. It is off until a
server flag or a client screen turns it on. Direct connections and the live Hello
admission check do not depend on it, and a lost directory changes neither.

Discovery sockets talk only to private (10/8, 172.16/12, 192.168/16), link-local
(169.254/16) and loopback addresses, and send with an IP hop limit of 1, so routers do
not forward their packets. Listing servers on the internet is not supported.

## Run a server

Discovery works with the TCP hosts: `--net-host --server-mode` and
[`--net-host --session`](@ref session-join). A host accepts only this computer by default.
Add `--host 0.0.0.0` for every interface, or `--host <ipv4>` for one.
Without it, the server refuses to start with `--lan-announce` or a directory on another
computer, unless `--discovery-interface 127.0.0.1` keeps the announcements on this one.

| Flag | Effect |
| --- | --- |
| `--lan-announce` | Broadcast a beacon every two seconds. |
| `--server-name <name>` | Public name, 1–64 bytes. |
| `--world-name <name>` | Name stored in the hosted world's metadata and shown in the list, 1–40 bytes. |
| `--discovery-interface <ipv4>` | Use one local address. Without it, beacons use every local interface. |
| `--discovery-port <port>` | Beacon port, 27841 by default. |
| `--directory <ipv4:port>` | Register with a directory. Requires one explicit local address, from `--host` or `--discovery-interface`. |
| `--directory-token-file <file>` | The server's token: 64 lowercase hex digits. On Linux only its owner may have access. |
| `--directory-plaintext` | Allow the token to cross the network unencrypted. Required unless the directory is on this machine. |

With either feature on, the server also answers reachability probes on the UDP port
with the same number as its TCP port. Allow that UDP port, the TCP port and UDP 27841
through the firewall. It answers any local address, up to 8 probes a second from each and 64
in total. A reply is never larger than the 560-byte probe. A probe reply does not prove
that TCP admission will succeed.

`--net-join --lan-discover` joins the first compatible LAN server with room that accepts
new players. It exits with an error after 15 seconds and lists the servers it refused.
Add `--session` to look for session hosts only; without it they count as incompatible. The
seed and preset must match the host's.

A session keeps a lost player's place. When every place is taken or kept, its host announces
that it accepts returning players only, even if fewer players are connected.

## Client API

`Net::ServerBrowser` merges LAN beacons, the directory and typed addresses into one list.
The client owns one and polls it every frame. A screen gets it through
`GameUi::kServerBrowser` and gets this client's identity through `GameUi::kServerIdentity`.

1. Call `Start` when the screen opens. Set `lan`, and `directory` if the player chose one.
2. Read `Servers`, `Directory` and `LanAvailable` each frame. Filter and sort in the screen.
3. Use `Refresh` for the refresh button, and `AddDirect` for typed, favourite and recent
   addresses. The screen stores favourites and recent servers.
4. Call `Stop` when the screen closes. This closes the sockets and drops pending work.

A row reports how it was found, server and world names, player count, capacity, human and
bot counts, ping, and whether it is online, stale or unreachable. `server.admission` is
`AcceptingNew` or `ReturningOnly`; `full` is separate, because a server can keep free places
for returning players. `mismatch` gives the first difference that admission would refuse.
`World` means that the player can join after loading the advertised seed and preset.
Rows are unauthenticated claims, so show names as plain text.

The TCP host counts occupied slots. It runs no bots and gives a vacant slot to any matching
player, so it reports zero bots and `AcceptingNew`. A human is any remote connection: the
server cannot tell whether a person controls it. `RuntimeTcpHost::Population` holds these
facts and must follow any change to admission.

## LAN and public data

The receiver requires the advertised address to match the sender. It keeps up to 128
endpoints and drops a row six seconds after its last valid beacon. It limits the packets
it reads from each source and in total.

Fields below use one TAB separator and a single final LF per message. A beacon is at
most 496 bytes. The identity occupies the final ten fields.

```text
LUM3  IPv4:port  name  world  players  maximum  bots  admission  identity
identity = protocol  engine  replication  mods  rocks  seed  tickHz  preset  configuration  content
```

Use canonical unsigned decimal with no leading zeros. The seed is 64 bits. Protocol,
port, tick rate and maximum are positive 16-bit values. Players range from zero
through maximum and include bots. Admission is `N` for accepting new players or `R` for
returning players only. A server name takes 1–64 UTF-8 bytes and a world name 1–40, without control characters, leading or
trailing ASCII spaces, line separators or bidi overrides. Preset and configuration
take 1–64 bytes each and content takes 1–128. These labels allow ASCII letters,
digits and `_.-:`. `engine` is the engine version as `major.minor.patch` and `mods` is the 64-bit
mod-set identity. `rocks` is the 64-bit digest of the installed rock content pack, or zero
without one; a join refuses another value. All fields are public, including the seed. Keep credentials,
reconnect data and private labels out of advertisements.

## Run the directory

`luminumbra_directory` is a separate program for Linux and Windows. It needs no game data.

1. Create a credentials file with one approved server per line: its local IPv4 endpoint,
   one space and a unique random token. Only the directory's account may read the file.
   Give each server its own token privately. Replace the sample address:

   ```sh
   umask 077
   printf '192.168.1.20:27015 %s\n' "$(openssl rand -hex 32)" > directory.keys
   bin/luminumbra_directory directory.keys --listen 192.168.1.10:27840
   ```

2. Without `--listen` it serves only this machine, on `127.0.0.1:27840`. The protocol is
   plaintext: another device on the network can read a token and then change that
   server's listing until you replace the token. A token gives no access to the game
   server.
3. To run it as a Linux service, install `config/luminumbra-directory.service` and follow
   the comments in it.
4. To replace a token, edit the file and restart. A restart clears the list, and servers
   register again within about ten seconds.

The directory probes each listed server every ten seconds over UDP. A 560-byte challenge
contains `LUP1`, a fresh 32-digit hex nonce and space padding, separated by TABs. The reply
contains `LUR1`, the nonce and the beacon. Only the expected source and outstanding nonce
count. After three seconds without a reply the server is listed as unreachable.

## Directory protocol and failure handling

Send one line per TCP connection, at most 592 bytes. Read the reply through EOF.
The directory allows 64 connections with a three-second total deadline. Each address
other than loopback may hold 8 connections and send 16 requests a second. It accepts up to 512 provisioned endpoints and 256 live leases. Each fixed second allows
256 requests globally, including malformed lines, with separate caps of 128
publication attempts and 64 queries. Excess load can deny directory access.

```text
REGISTER   token  beacon
HEARTBEAT  token  beacon
LIST       limit  after  filter  identity
```

Use `EncodeDirectoryPublication` and `EncodeDirectoryQuery` to construct requests.
Registration is idempotent for the owner. A heartbeat requires a live lease.
Both authenticate against the exact provisioned address and port. Only a successful
write renews the 30-second lease. Replies are `OK`, `INVALID`, `UNAUTHORIZED`,
`EXPIRED`, `CAPACITY` or `LIMIT`.

Use a limit of 1–32, `-` for the first cursor and `all` or `compatible` for the filter.
A successful query starts with `OK` and the next exclusive endpoint cursor, or `-`
at the end. Rows follow in lexical endpoint order, each with probe status
(`unknown`, `reachable`, `unreachable` or `mismatch`), `compatible` or `incompatible`,
`open` or `full`, and the beacon. Compatibility requires equal identity fields and
no probe mismatch, but the engine version follows the join rule: any two 0.x versions
match, and from 1.0.0 only the major and minor versions must be equal. Pages reflect current leases and may change between requests.

The server publishes every ten seconds through nonblocking sockets on its tick thread.
After a failure or a three-second timeout the next attempt registers again. A directory
that hangs, refuses or disappears never delays a tick, removes a LAN row or closes a
direct connection.
