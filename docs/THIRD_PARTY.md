# Installer third-party notices

The standalone Web Serial flasher (`esp-serial-flasher.mjs`) has no runtime JS dependencies and
loads unmodified target flasher stubs from `esp-flasher-stub` 2.2.0:

| Component | License and copyright notices | Upstream source |
| --- | --- | --- |
| esp-flasher-stub 2.2.0 (`esp32`, `esp32c3`, `esp32c6`, `esp32s3`) | [Apache-2.0](vendor/esp-flasher-stub-2.2.0.LICENSE-APACHE) or [MIT](vendor/esp-flasher-stub-2.2.0.LICENSE-MIT) | [Release package](https://www.npmjs.com/package/esp-flasher-stub/v/2.2.0) |

These notices accompany the unchanged stub JSON payloads in the assembled installer site.
`scripts/verify-vendored-stub.sh` pins their exact bytes; `--source` also compares them
with their upstream npm distribution (`sha512-bkoFZf/BJV9cYqZdP4T+ktzGlMr6Y0OpMWEHkhL7BCLqrzjA7pve4PXASIRyYWQlMm7RHkKdrULyrEBJB+llaw==`).
CI runs this bounded network check in the unprivileged host job; a mismatch or unavailable source
fails that gate. Offline repository lint does not fetch it.
