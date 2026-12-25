# Release signing

This page is for the project owner, who holds every signing key, and for players who
check a download. [Mod packages](mod-signing.md) use separate keys.

## Status

No key or certificate is configured.

- **Downloads.** Releases before 1.0.0 are published without a download signature, and
  their release page says so. From 1.0.0, including its release candidates, the release
  workflow fails without the download signature.
- **Windows programs.** No paid code-signing certificate is needed, also for 1.0.0 and
  later (owner decision, 2026-12-23). Without one the programs are published unsigned.
  The release page says so, says that Windows may show an unknown-publisher warning, and
  shows how to check the SHA-256 checksum. Checksums are required for every release.

## What is signed

- **All downloads.** `luminumbra-<version>-SHA256SUMS` lists the SHA-256 of every
  release file. `luminumbra-<version>-SHA256SUMS.sig` is its Ed25519 signature. This is
  the Linux signature, and it covers the Windows and source files too.
- **Windows programs.** With a certificate, `luminumbra_client_app.exe` and
  `luminumbra_server_app.exe` carry Authenticode signatures with a timestamp.

`config/release-signing.json` lists the trusted public keys and Windows publishers.
Each entry has a `first_version` and may have a `last_version`. Once an entry covers a
version, that version must be signed, also before 1.0.0.

A Windows package is accepted as unsigned only if no publisher entry covers the version
and no program in it carries a signature. Everything else must pass: a damaged signature,
a signature that does not match its program, one signed program without the other, or a
signer that is not listed refuses the release. A configured certificate or password is
always used: if signing fails, the release stops.

The release workflow signs, then verifies, then uploads. `tools/release/verify_release.py`
repeats the checks on the published files and reports `release-signature` and
`windows-authenticode`. An accepted package without signatures has the status `UNSIGNED`,
not `PASS`. Only the Windows build job checks the certificate chain; other
systems check that the signature is present and matches the program.

## Check a download

Download the release files, the manifest and its `.sig` into one folder. Take the
public key from `config/release-signing.json` in this repository, not from the release
page. Then run:

```sh
printf '%s' '<public_key>' | base64 -d > release.der
openssl pkeyutl -verify -pubin -keyform DER -inkey release.der -rawin \
  -in luminumbra-<version>-SHA256SUMS -sigfile luminumbra-<version>-SHA256SUMS.sig
sha256sum --check --ignore-missing luminumbra-<version>-SHA256SUMS
```

The first line of the manifest must name the version that you wanted.

An unsigned Windows package needs no extra tools. In PowerShell, run
`Get-FileHash <downloaded zip> -Algorithm SHA256` and compare the result with the line for
that file in `SHA256SUMS-windows` on the release page. A checksum detects a damaged or
replaced download, but does not prove who made it.

## Set up signing (owner only)

Do this on a computer that you control. Automation never creates or stores a key.

1. Create the release key, and keep an offline backup:

   ```sh
   openssl genpkey -algorithm ed25519 -out release-key.pem
   openssl pkey -in release-key.pem -pubout -outform DER | base64 -w0
   ```

2. Add the contents of `release-key.pem` as the Actions secret
   `RELEASE_PACKAGE_SIGNING_KEY`. It must differ from `RELEASE_SIGNING_KEY`, which signs
   tags.
3. Add the public key to `release_keys` through a reviewed pull request, with the first
   version that it signs:

   ```json
   {"public_key": "<base64>", "first_version": "0.4.0"}
   ```

4. For Windows, add the secrets `WINDOWS_SIGNING_CERTIFICATE` (a base64 PFX file) and
   `WINDOWS_SIGNING_PASSWORD`. Add the exact certificate subject to `windows_publishers`.

Public certificate authorities now keep code-signing keys in hardware or in a cloud
service, so a new certificate may not be exportable as a PFX file. A cloud service needs
a different signing step in `release.yml`. The checks after it stay the same.

## Rotate or retire a key

- **Planned change:** set `last_version` on the old entry and add the new key from the
  next version. Then replace the secret. Old releases stay verifiable.
- **Lost key:** do the same. Nothing published becomes invalid.
- **Stolen key:** remove the secret and the entry, and publish a security advisory. Sign
  the affected releases again with a new key only after checking their files against the
  build attestations. For Windows, also ask the issuer to revoke the certificate.
- Review who can read or change the secrets at every minor release. Replace the release
  key at least every two years.
