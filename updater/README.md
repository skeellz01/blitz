# Signing a Blitz release

The desktop helper embeds the Ed25519 public key in `release.pub`. Keep the private key outside the checkout, back it up securely and never attach it to a release. Keep using the same signing key for later versions. A replacement public key needs to reach existing installations through a release signed with their trusted key.

Run **Package desktop release** on the reviewed release commit. Check the workflow run and the selected commit before signing. Download its assembled candidate into an empty folder and run the local signer with Python 3 and OpenSSL 3 or newer.

```sh
gh run download RUN_ID -n blitz-release-candidate -D build/candidate
python3 updater/sign_release.py v1.2.0 build/candidate
```

The signer defaults to `~/.config/blitz-release/ed25519.pem`. It checks the exact names and SHA-256 hashes of all four archives, signs the original manifest bytes, and verifies that the signature matches the embedded public key.

Attach all four archives, `SHA256SUMS.txt` and `SHA256SUMS.txt.sig` to the same GitHub release before publishing it as the latest stable release. Use a new tag for each release. Keep the signed manifest byte-for-byte intact.

## Local tests

Run `go test ./...` in this directory. Tests simulate GitHub over an in-memory transport, create a temporary signing key, and install into a temporary folder. Production builds use fixed GitHub URLs and the embedded public key.
