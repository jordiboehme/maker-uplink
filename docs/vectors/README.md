# Test vectors for the Uplink protocol

Licence: MIT OR Apache-2.0 (like `docs/protocol.md`). The rest of the repository is GPL-3.0.

These files are used by the Rust client and by the box firmware tests. Both sides must give the same results. All hex is lower case.

| File | Content |
|---|---|
| `intro.json` | Array of `{name, app_versions, key_id_hex, app_bytes_hex, box_status, box_version, box_versions, box_bytes_hex}`. The app and box intro bytes for a set of cases (pairing, keyed, status 1 to 4). |
| `frames.json` | Object `{pairing_psk_hex, frames}`. `frames` is an array of `{name, kind, payload_hex, plaintext_hex}`. `plaintext_hex` is the kind byte followed by the payload. `pairing_psk_hex` is SHA-256 of the ASCII text `maker-uplink pairing v1`. |
| `chunks.json` | Array of `{name, run_hex, chunk_max_bytes, boundaries, sha256s}`. `boundaries` are `[start, end]` byte offsets into the run, end exclusive. `sha256s` are of the raw bytes of each chunk. |
| `messages.json` | Array of `{name, direction, message}`. One example of each message. `direction` is `app` (app to box) or `box` (box to app). |
| `handshake.json` | Object `{cases}`. Each case is `{name, psk_hex, app_intro_hex, box_intro_hex, prologue_hex, init_ephemeral_hex, resp_ephemeral_hex, msg1_hex, msg2_hex, handshake_hash_hex, transport}`. One Noise handshake with fixed ephemeral private keys: once with the pairing PSK, once with a paired key (`0x42` 32 times). The intros are the first case of `intro.json`. `transport` is an array of `{from, plaintext_hex, ciphertext_hex}`, the first transport message from the app and then the first from the box. |
| `pairing.json` | One ML-KEM-1024 pairing with fixed seeds: keygen seed `d` and `z` (bytes 0x00 to 0x3f), encapsulation seed `m` (bytes 0x40 to 0x5f), `box_random` (bytes 0x60 to 0x7f), and the handshake hash (SHA-256 of the ASCII text `example handshake`). It lists `ek`, `ct`, `ss`, `info` and the derived `key`. |

How `pairing.json` was made: `libcrux-ml-kem` 0.0.13 (`generate_key_pair`, `encapsulate`) and `hkdf` 0.13.0 with `sha2` 0.11.3. It was checked with a second implementation (OpenSSL through Python `cryptography`): the same `ek` from the seed, the same `ss` from `ct`, and the same `key`. The box core checks it with a third one, mlkem-native.

How `handshake.json` was made: `client/tests/handshake_vector.rs` with `snow` 0.10.3. Run it with `UPDATE_VECTORS=1` to write the file again. Without it, the test checks the file. The box core checks it with noise-c.
