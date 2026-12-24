# Release signing

This page is for the project owner, who holds every signing key, and for players who
check a download. [Mod packages](mod-signing.md) use separate keys.

## Status

No key is configured. Releases before 1.0.0 are therefore published unsigned, and
their release page says so. From 1.0.0, including its release candidates, the release
workflow fails if a download or a Windows program is unsigned.

## What is signed

- **All downloads.** `luminumbra-<version>-SHA256SUMS` lists the SHA-256 of every
  release file. `luminumbra-<version>-SHA256SUMS.sig` is its Ed25519 signature. This is
  the Linux signature, and it covers the Windows and source files too.
- **Windows programs.** `luminumbra_client_app.exe` and `luminumbra_server_app.exe`
  carry Authenticode signatures with a timestamp.

`config/release-signing.json` lists the trusted public keys and Windows publishers.
Each entry has a `first_version` and may have a `last_version`. Once an entry covers a
version, that version must be signed, also before 1.0.0.

The release workflow signs, then verifies, then uploads. `tools/release/verify_release.py`
repeats the checks on the published files and reports `release-signature` and
`windows-authenticode`. Only the Windows build job checks the certificate chain; other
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

`sha256sum` warns about one improperly formatted line: the header with the version.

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
