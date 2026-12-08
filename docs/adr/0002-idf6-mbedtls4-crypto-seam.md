# ADR-0002: Port crypto bindings to PSA for ESP-IDF 6

**Status:** accepted; executed 2026-09-24 as patch 0006 on ESP-IDF v6.1.
**Date:** 2026-07-08; revised 2026-09-24.
**References:** issues [#61](https://github.com/0Bu/tesla-key-esp32/issues/61),
[#65](https://github.com/0Bu/tesla-key-esp32/issues/65), [ADR-0005](0005-tesla-ble-seam.md).

## Context

Mbed TLS 4 removes the legacy bindings used by tesla-ble (originally v5.2.0, still active at v6.4.0).
Reimplementing protocol crypto in-house was rejected.

## Decision

Carry one ordered, hash-checked repository patch (`0006-port-crypto-bindings-to-psa.patch`) instead of a
fork, retain upstream protocol wire bytes and PEM/NVS keys, and retire the patch once upstream adopts
equivalent PSA support.

## Execution

Patch 0006 ports tesla-ble (v5.2.0–v6.4.0) to PSA on ESP-IDF v6.1 (currently pinned at v6.1.1 / Mbed TLS 4.1.1). PSA owns P-256 key
generation/agreement, AES-128-GCM, HMAC-SHA256, hashes, and RNG. `mbedtls_pk` still imports/exports
legacy SEC1 PEM, preserving enrolled keys and NVS. Failed nonce generation aborts `Peer::encrypt`.
First-boot key load and generation run with SAR-ADC entropy before the radios start.

`psa_aead_verify` verifies AES-GCM response tags using `construct_response_ad_buffer` (`TAG_COUNTER` =
`AES_GCM_Response_data.counter`), while request-only `construct_ad_buffer` rejects
`SIGNATURE_TYPE_AES_GCM_RESPONSE`. Any decryption or verification failure wipes the full caller output
capacity (`mbedtls_platform_zeroize`). `Peer::update_session` retains upstream peer-validity checks
(session metadata without a shared secret cannot initialize a fresh peer).
[Protocol mapping](0005-tesla-ble-seam.md#2-platform-forced-departures-and-reference-deviations)

V1 tests the pinned Mbed TLS software drivers across P-256 public export, `SHA1(X)[:16]` ECDH
derivation, session HMAC/tag, GCM ciphertext/tag, independent response AAD, wrong-counter and
tampered-tag refusal, VIN BLE name, legacy PEM export/reload, and the mirrored key fingerprint; it does
not run Mbed TLS 3.6, hardware PSA drivers, or the firmware fingerprint helper. See the
[protocol harness](../../test/README.md#logic-ble-protocol-and-presentation).

The pinned v6.1.1 build uses registry archives for cJSON and MQTT (Git resolution of their submodules
hashes cache-dependent gitlink paths) and keeps IDF's component-private Mbed TLS `-Os` (historical `-Og`
exceeded slot/policy limits on C6). [Current build inputs and flags](../DEVELOPMENT.md#build-and-evidence-contracts)

Do not install a 5.x-built app under a v6.1 bootloader.
[Retained-bootloader admission](../DEVELOPMENT.md#retained-bootloader-references)

## Consequences

Every IDF migration also updates the harness `MBEDTLS_REF` and dependency contract `MBEDTLS_COMMIT`
to the image's exact submodule and reruns V1 vectors; the build fails closed on a mismatch. The patch
remains a temporary maintenance seam that preserves Tesla wire semantics and PEM/NVS keys; compilation
alone does not establish vehicle or hardware acceptance.
