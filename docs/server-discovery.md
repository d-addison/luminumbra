# LAN discovery and public directory {#server-discovery}

Discovery supplies candidate IPv4 endpoints. Direct connections and the live Hello
admission check remain independent. The engine exposes a datagram codec, a LAN cache
and an opt-in publisher. Applications own LAN sockets and the directory TLS client.
The dedicated server starts with no discovery traffic.

## LAN and public data

Build a `ServerAdvertisement` from the listening endpoint, public name, player counts
and `PublicIdentity(hello)`. Send `EncodeBeacon` as one UDP datagram every two seconds
on the local subnet, using an agreed broadcast port such as 27841. Pass the received
datagram and actual source IPv4 address to `LanDiscovery::Observe`. Reject truncated
receives. Use local monotonic milliseconds for every discovery clock.

The receiver requires the advertised address to match the sender, retains up to 128
endpoints and replaces matching rows. `Snapshot` and `Prune` drop rows six seconds
after the last valid beacon. LAN claims are unauthenticated. Limit datagrams processed
per poll, restrict reception to local interfaces and display names as untrusted text.

Fields below use one TAB separator and a single final LF per message. A beacon is at
most 448 bytes. The identity occupies the final six fields.

```text
LUM1  IPv4:port  name  players  maximum  identity
identity = protocol  seed  tickHz  preset  configuration  content
```

Use canonical unsigned decimal with no leading zeros. The seed is 64 bits. Protocol,
port, tick rate and maximum are positive 16-bit values. Players range from zero
through maximum. Names take 1–64 UTF-8 bytes without control characters, leading or
trailing ASCII spaces, line separators or bidi overrides. Preset and configuration
take 1–64 bytes each and content takes 1–128. These labels allow ASCII letters,
digits and `_.-:`. All fields are public, including the seed. Keep credentials,
reconnect data and private labels out of advertisements.

## Run the directory

1. On Linux, create an owner-readable credentials file with one approved public
   endpoint and one unique random 32-byte bearer token per line. Use a single space
   between them and lowercase hex for the token. For example, replace the sample
   address with a host you administer, then provision its token privately.

   ```sh
   umask 077
   printf '192.0.2.7:4000 %s\n' "$(openssl rand -hex 32)" > directory.keys
   bin/luminumbra_directory directory.keys
   ```

2. Run one instance under an unprivileged account. Forward a TLS TCP listener to
   `127.0.0.1:27840` on the same trusted machine. Verify the proxy certificate on
   clients, disable request logging and early data, and limit connections per source
   at the proxy. The loopback backend speaks plaintext. Keep its network namespace
   private. A stolen token permits updates for that endpoint until rotation. Replace
   its file entry and restart to rotate. Restart clears all in-memory leases.
3. Permit outbound UDP to approved endpoints and return traffic. On each participating
   host, bind UDP on the advertised TCP port and answer the directory with
   `AnswerDiscoveryProbe` using the live public advertisement. Restrict this responder
   to the directory source and rate-limit it. The directory sends at most eight
   challenges per 100 ms. A 512-byte challenge contains `LUP1`, a fresh 32-digit
   hex nonce and space padding, separated by TABs. The shorter reply contains
   `LUR1`, the nonce and the beacon. Only the expected source and outstanding nonce
   count. A three-second timeout marks the endpoint unreachable. UDP success
   establishes responder reachability only. TCP admission can still fail.

## Directory protocol and failure handling

Send one line per TLS connection, at most 544 bytes. Read the reply through EOF.
The backend allows 64 connections with a three-second total deadline. It accepts
up to 512 provisioned endpoints and 256 live leases. Each fixed second allows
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
no probe mismatch. Pages reflect current leases and may change between requests.

Enable `DirectoryPublisher` explicitly. Its `Poll` offers a registration or heartbeat
every ten seconds. Hand off each attempt to a bounded worker without waiting,
drop work if busy and deliver `Complete` on the publisher thread with the matching
sequence. After failure or a three-second timeout the next attempt registers again.
Keep all DNS, TLS, sockets and retries off the simulation thread. Directory failure
never invalidates a LAN row or closes a direct connection.
