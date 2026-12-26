# Where a guest reads JSON

The client assembles and checks one transfer. While restoring, each poll calls
`SessionGuest::Advance`, which copies the bytes into one worker and then polls its
future. Duplicate pieces and accepts do not launch new workers. A history restart
or reconnect can require another checkpoint. A successful replay needs none.
Two transfers at the same tick need not contain the same world.

Within one restore the checkpoint reader checks framing, configuration, metadata
and owner inputs, then stages an indexed save for the ordinary world loader and
future cold reads. The original path repeats work even on the first join.

* Each terrain and water record gets a depth scan, a string copy, another depth
  scan in the decoder, a JSON and base64 decode and a canonical re-encode.
  Staging encodes the same record again for compression. A resident usually
  needs another decode from the scratch file. Cold records can use admission
  facts without materializing a chunk.
* Commit checks the plant and optional creature documents individually and
  against the other stores. Preparation reads plants separately and again with
  the roster. That makes four plant decodes (two parser passes each) and three
  creature decodes for a populated snapshot. Creature admission also reconstructs
  components and checks canonical serialization. Metadata readers already share
  some parses during world preparation.

These are source-level counts. The reported CPU share does not separate parsing,
copying and validation or tell us the mix of chunks and entities. The useful
target is redundant decoding and serialization within a restore. Keep fresh
bounded reads, exact byte comparisons, cross-store checks and final verification.

The restore now passes the canonical record bytes straight to compression and
offers the decoded chunks to the existing bounded world reader. A resident can
take a chunk once when the full record matches. Overflow uses the ordinary
region decoder. Matching plant and creature members share one successful decode
through preparation, and metadata uses the existing JSON read scope. A new join
still checks the entire transfer, including the canonical chunk round trip.
