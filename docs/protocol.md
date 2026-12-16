# The Uplink protocol, version 1

Licence: MIT OR Apache-2.0 (this file and `docs/vectors/`). The rest of the repository is GPL-3.0.

This file says how an app (for example FlatCraft) talks to a Maker Uplink box over Wi-Fi. The test vectors in `docs/vectors/` are used by both sides. If a vector and this text disagree, that is a bug: fix one of them.

Words: "app" is the program on the computer. "Box" is the ESPHome device with the plotter on USB. "Run" is one stream of plotter commands. "Chunk" is one piece of a run.

All numbers on the wire are big-endian. "u8", "u16" and so on are unsigned.

## Discovery

The box announces the mDNS service `_maker-uplink._tcp` on TCP port **6060**. TXT keys:

| Key | Meaning |
|---|---|
| `id` | Box id: 12 hex characters of the MAC address |
| `name` | Name of the box |
| `proto` | Comma list of protocol versions, for example `1` |
| `state` | State name (see States) |
| `pairing` | `1` while the pairing window is open, else `0` |

An app may also connect to an address that a person typed in.

## Intro

The intro is plain text, before Noise. It lets both sides pick a version before any key is used.

App sends:

| Field | Size | Meaning |
|---|---|---|
| magic | 4 | ASCII `MKUP` |
| n | 1 | Number of versions, 1 to 8 |
| versions | n | Version bytes, ascending |
| key id | 16 | The id of the app's key. All zero means pairing |

Box answers:

| Field | Size | Meaning |
|---|---|---|
| magic | 4 | ASCII `MKUP` |
| status | 1 | See below |
| version | 1 | The chosen version, 0 when none |
| n | 1 | Number of versions the box speaks |
| versions | n | Version bytes, ascending |

Both sides use the highest version they have in common. Version 1 is the only version.

Status:

| Status | Meaning |
|---|---|
| 0 | ok |
| 1 | no common version |
| 2 | unknown key |
| 3 | pairing not open |
| 4 | busy: more than 4 connections, or another pairing is running |

On any status but 0 the box closes the connection. With status 1 the app can read the box's versions and tell the person which side to update.

Vectors: `docs/vectors/intro.json`.

## Noise

The handshake is `Noise_NNpsk0_25519_ChaChaPoly_SHA256`. The app is the initiator.

- Prologue: ASCII `maker-uplink/1`, then the app intro bytes, then the box intro bytes.
- PSK: the app's paired key (32 bytes). For key id zero (pairing) the PSK is SHA-256 of the ASCII text `maker-uplink pairing v1`. That is `1b35f146135d6de6b7c7b6d5a46a6e90c562d31d319070eb1138a3527cf34e58`.
- Handshake payloads are empty.

The pairing PSK is public. A pairing connection is encrypted, but not secret from someone who is on the network during the pairing window. See the residual risks under Pairing.

## Frames

Every handshake message and every transport message is sent as a u16 length, then that many bytes. The first handshake message goes from the app, the second from the box. After the handshake, each transport message is one encrypted frame.

The transport plaintext starts with a kind byte:

| Kind | Meaning |
|---|---|
| `0x01` | JSON: one UTF-8 JSON object |
| `0x02` | Chunk data: raw bytes |

The plaintext is at most 65519 bytes, so a data frame carries at most 65518 data bytes. (The Noise limit is 65535 bytes per message; 16 bytes are the authentication tag.)

Vectors: `docs/vectors/frames.json`. A frame there lists the payload and the plaintext (kind byte plus payload). The encryption is not in the vectors, because it depends on the keys of a live handshake.

## Requests and answers

Every message from the app has `type` and `req`. `req` is a u32, starts at 1 and grows on each request of a connection.

The box answers each request with one of:

- `{"type":"ok","req":n, ...}`
- `{"type":"error","req":n,"code":"...","message":"..."}`

Error codes: `bad_request`, `unknown_type`, `state`, `busy`, `not_holder`, `chunk_check`, `run_check`, `kind`, `unknown_run`, `update`, `kem`.

Unknown fields are ignored on both sides. The `message` text is for people. Code must use `code`.

## Keepalive

The app sends a request at least every 10 s. When it has nothing else to send, it sends `state`. The box closes a connection after 30 s without a frame from the app. The app treats a connection as dead after 30 s without a frame from the box. `state` works on every connection, also on a pairing connection.

## Messages

Vectors for every message below, in both directions: `docs/vectors/messages.json`.

### Box messages without `req` (pushes)

**`hello`** is the first message after the handshake:

```
{"type":"hello","protocol":1,
 "box":{"id","name","firmware","board"},
 "limits":{"slots":2,"slot_bytes":2097152,"chunk_max_bytes":8388608},
 "kems":["ML-KEM-1024"],
 "driver":{"name":"test"|"silhouette-gpgl","framing":"gpgl"},
 "machine":{"connected":bool,"vendor":u16|null,"product":u16|null,"name":str|null},
 "state":<state object>}
```

**`state`** is sent on every change, to every connection, the pairing connection included. It is also the `state` field of the answer to the request `state`. A change of `bytes_sent` alone is pushed at most 4 times a second per connection. Every other change is pushed at once and carries the newest `bytes_sent`.

```
{"type":"state","state":"no_machine"|"idle"|"loaded"|"running"|"stalled"|"paused"|"sent"|"done"|"failed"|"stopped",
 "run_id":str|null,"run_name":str|null,
 "bytes_total":u64,"bytes_sent":u64,
 "chunks_total":u32,"chunk_next":u32|null,
 "reason":str|null,
 "holder":{"job_id","job_name","holder_name"}|null,
 "waiting":<wait>|null}
```

`bytes_sent` counts run bytes that the plotter accepted. `chunk_next` is the chunk the box wants next. It is null when the box has all chunks or is not loading. `<wait>` has the same fields as the request `waiting`.

**`want`**: `{"type":"want","run_id","index"}`. Sent when a slot is free and chunks are missing. The box asks for one chunk at a time: `index` is always `chunk_next`. It never asks twice for the same index. The next `want` comes after that chunk arrived. `want` goes to every connection, the pairing connection included, not only to the holder. Sending chunks needs no hold. So after a reconnect the app sends `chunk_next` from `state` without a new `hold`, and the box then asks for the next one. To start, resume, set `waiting`, upload or get events on the new connection, the app sends `hold` again (see Holding).

**`event`**: `{"type":"event","source":"button"|"home_assistant","action":"continue","wait_id":str}`. Sent only to the holder.

**Pairing pushes:**

- `pair_wait`: the box waits for the short press.
- `paired` `{"key_id":<32 hex chars>,"box_random":<base64 of 32 bytes>,"ct":<base64 of the ML-KEM ciphertext>}`
- `pair_failed` `{"reason":"timeout"|"full"|"closed"}`. With 8 keys the box sends `pair_failed` with `full` right after the ok, without waiting for the press. When the window closed before the `pair`, it sends `pair_failed` with `closed` the same way.

The key itself never travels.

### App requests

- **`state`**: answer ok with `state`.
- **`pair`** `{"app_name","kem":"ML-KEM-1024","ek":<base64 of the app's fresh ML-KEM encapsulation key>}`. Only on a pairing connection. Answer ok, then the pairing pushes. A missing or unknown `kem`, or an `ek` that fails the FIPS 203 encapsulation key check, gets `kem`. There is no pairing without ML-KEM. A second `pair` while one waits for the press gets `state`. `pair` on a keyed connection gets `bad_request`. The pairing window is 2 minutes from the long press. The window closes after a pairing worked. The box keeps up to 8 keys. A 9th pairing gets `pair_failed` with `full` at once.
- On a pairing connection every request except `state` and `pair` gets `bad_request`.
- **`unpair`**: answer ok. The box deletes the key of this connection and closes it.
- **`hold`** `{"job_id","job_name","holder_id","holder_name"}`: answer ok, or `busy` with a `holder` field. `holder_id` is random per running app (per process). The same `holder_id` may hold again after a reconnect.
- **`release`** `{"job_id","holder_id"}`: answer ok, or `not_holder`.
- **`upload`** `{"run_id","name","kind":"stream","size","sha256","chunks"}`: answer ok. Needs the hold and the state `idle` or `done`. When another app holds the box, the answer is `busy` with `holder`. When nobody holds it, the answer is `not_holder`. A `kind` other than `stream` gets `kind`. `size` and `sha256` are of the whole raw run. A run id that was started before gets `state`; each run needs a new id. In `done` an upload starts loading again.
- **`chunk`** `{"run_id","index","size","packed_size","sha256"}`, followed by `ceil(packed_size / 65518)` data frames (kind `0x02`) that together hold the packed bytes. The box answers after it checked the chunk: ok, or `chunk_check`. When the check fails before the start, the run is dropped and the state is `idle` with the reason `chunk_check`. When it fails after the start, the run is `failed` with that reason. An index that is already stored or sent gets ok with `"duplicate":true`, and the data is discarded. An index that is not `chunk_next` gets `state`. A chunk that comes while both slots are full gets `state`; the app waits for `want`.
- **`start`**, **`pause`**, **`resume`**, **`stop`**, each with `{"run_id"}`: answer ok. Repeating one on the same run has no second effect and still answers ok. `start` needs the state `loaded`. A run id can be started once. Only the holder may start and resume; any other app gets `state`. Any app may pause and stop. `pause` works in `running` and `stalled`. `stop` on a loaded run that was not started drops it: the state is `idle` with the reason `stopped`. When the box has no run, these get `state`. A `run_id` that is not the box's run gets `unknown_run`. The same holds for `reset_done` and `machine_stopped`.
- **`reset_done`** `{"run_id"}`: the person reset the plotter with its own button. Allowed in `failed` or `stopped`, and only after the box saw the plotter disconnect and connect again since the run ended. Then the state is `idle`. Otherwise the answer is `state`. Any connection may send it, no hold needed. A repeat of a reset that worked answers ok and has no second effect, until the next upload. In any other `idle` the answer is `state`.
- **`machine_stopped`** `{"run_id"}`: the person says the plotter stopped moving. In `sent` the state becomes `done`. Elsewhere the answer is `state`. Any connection may send it, no hold needed. A repeat answers ok and has no second effect.
- **`waiting`** `{"wait_id":str|null,"job","step","actions":[str]}`: sets or clears what the person should do next. Holder only: any other connection gets `not_holder`.
- **`update`** `{"action":"check"|"install"}`: answer ok with `{"available":str|null}`. `install` during `loaded`, `running`, `stalled`, `paused` or `sent` gets `update`.

## States

The state names are `no_machine` (nothing plugged in), `idle`, `loaded`, `running`, `stalled` (a streamed run waits for its next chunk), `paused`, `sent`, `done`, `failed` (with `reason`) and `stopped`.

| From | Event | To |
|---|---|---|
| idle, done | `upload` by the holder | idle, loading the new run |
| idle | first chunks (all, or two for a streamed run) arrived and checked | loaded |
| idle, loaded | a chunk or the whole run fails its check before the start | idle with the reason `chunk_check` or `run_check`: the run is dropped, nothing was sent, no reset is needed |
| loaded | `start` by the holder | running |
| loaded | `stop` | idle with the reason `stopped`: the run is dropped |
| running, stalled | pause | paused, at the next safe point. The plotter holds back one command and may have more in its buffer |
| paused | `resume` by the holder | running |
| running, stalled, paused, sent | stop | stopped: nothing more is sent, not even `H` |
| running, stalled, paused, sent | write error, or plotter unplugged (reason `unplugged`) | failed: nothing more is sent |
| idle, loaded, done | plotter unplugged | no_machine. A loaded or loading run is dropped, with the reason `unplugged` |
| no_machine | plotter plugged in | idle |
| running | next chunk not there at a chunk boundary | stalled |
| stalled | the chunk arrived and was checked | running |
| running, stalled | a chunk or the whole run fails its check | failed: nothing more is sent |
| running | last command accepted | sent |
| sent | plotter ready, or `machine_stopped` (the person says it stopped) | done |
| failed, stopped | the box saw the plotter disconnect and connect again, and then `reset_done` (the person confirmed in the app that they reset it with its own button) | idle |

Also:

- A loaded run that is not started within 60 s goes back to `idle` with the reason `not started`.
- The box keeps the active run id and the last result in flash. After a power loss in a started run it comes back as `failed` with the reason `interrupted`. A run that was not started yet (loading or loaded) comes back as `idle` with the reason `interrupted`; it is dropped. It never goes on by itself. `failed` and `stopped` survive a restart.
- A started run that is not streamed needs no network. When the app comes back it sends `state` and gets the state or the result. The result is kept until the next upload.

## Chunks

A run is sent in chunks, so a run can be bigger than the memory of the box. The box keeps two chunks (two slots).

Commands are split by the framing rule `gpgl`: `ESC` (0x1b) plus one byte is a command. Otherwise a command is the bytes up to and including ETX (0x03). A run that ends inside a command cannot be sent.

How to cut a run:

1. Chunks hold whole commands. Add commands to a chunk, greedily, while the chunk stays at most `chunk_max_bytes` raw.
2. If the raw-deflate size of a chunk is above `slot_bytes`, split the chunk in two at the command boundary nearest its middle. Repeat until every part fits. When two command boundaries are equally near the middle, the earlier one is used. A single command that is still above `slot_bytes` when packed cannot be sent. That is an error in the client.
3. A single command above `chunk_max_bytes` cannot be sent. That is an error in the client.
4. Compress each chunk on its own as raw deflate (RFC 1951, no zlib header). The box can then unpack a chunk without the one before.
5. The chunk `sha256` is of the raw (unpacked) bytes. The run `size` and `sha256` (in `upload`) are of the whole raw run.

Vectors: `docs/vectors/chunks.json`. `boundaries` are byte offsets into the run, end exclusive. The vectors give the raw bytes and their hashes. They do not give compressed bytes, because different deflate encoders give different bytes.

## Loading and streaming

A run is `loaded` when chunks 0 to `min(2, chunks) - 1` have arrived and were checked. With 1 or 2 chunks, everything is on the box before the start.

With 3 or more chunks the run is streamed. After `start` the box sends `want` for each free slot. When the box reaches the end of a slot and the next chunk is missing, the state is `stalled` until it arrives. There is no timeout. The plotter just waits. Stop always works.

The last chunk must end with `H` and ETX for the driver `silhouette-gpgl`. The box checks the whole-run hash when the last chunk arrives. A mismatch fails the run with the code `run_check`. For a streamed run that can be after the knife has moved. The chunk hashes have already caught a broken chunk before it was sent.

## Pairing

The person opens the pairing window with a long press (5 s) on the box. It stays open for 2 minutes. The box keeps up to 8 keys. A short press on the box confirms the pairing.

An app that pairs connects with key id zero and the pairing PSK, sends `pair`, and waits.

### Pairing key (ML-KEM)

The app makes a fresh ML-KEM-1024 key pair (FIPS 203) for each pairing and sends `ek` in `pair`. After the short press the box makes 32 random bytes `box_random` and a random `key_id`. It encapsulates to `ek`, which gives `ct` and the shared secret `ss`. It derives the key, stores it with `key_id` and `app_name`, and sends `paired`. The app decapsulates `ct` and derives the same key:

```
key = HKDF-SHA256(
  salt = h,
  ikm  = ss || box_random,
  info = "maker-uplink pair v1" || 0x00 || "ML-KEM-1024" || 0x00 || SHA-256(ek) || SHA-256(ct),
  L    = 32)
```

`h` is the Noise handshake hash of the pairing connection. In the Rust crate `snow` that is `get_handshake_hash()`. In noise-c it is `noise_handshakestate_get_handshake_hash()`, called before the split. ESPHome keeps the handshake state as a protected member, so the box code reads it in a subclass.

To read the key, an attacker has to break both X25519 and ML-KEM. Later connections use this key as the Noise PSK, so recorded sessions stay safe if X25519 falls.

The app's `pair` call returns only after a keyed connection with the new key worked.

Vector: `docs/vectors/pairing.json`. It has fixed seeds, so every implementation must give the same `ek`, `ct`, `ss` and `key`.

### Residual risks

1. An attacker who is active on the network during the 2-minute window can still step in. Only a pairing code on a screen would close that. That is an idea for later.
2. Normal sessions get forward secrecy from X25519 only. Someone who records them and later steals the key from the box or the app could read them once X25519 falls.
3. The C code of mlkem-native on the ESP32-S3 (Xtensa) assumes constant-time 32-bit multiplication. This is not proven for that core. The box only encapsulates, once per pairing, so the exposure is small.

## Holding

A job holds the box from its first run to its last. Other paired apps see `busy` with the job's name. They may pause and stop, but not start or resume. The holder sends `release` at the end of the job.

The hold belongs to the `holder_id`, not to a connection. It lasts across a disconnect until `release`, or until it expires (see below). A new connection sends `hold` again with the same `holder_id`; the box accepts it while the hold is still that `holder_id`'s. Until then, on that connection, `start` and `resume` get `state`, `upload` gets `busy`, `waiting` gets `not_holder`, and events do not come. `chunk`, `state`, `pause`, `stop`, `reset_done` and `machine_stopped` need no hold.

A hold ends by itself when no connection has held it for 120 s and no run is active (the state is not `loaded`, `running`, `stalled`, `paused` or `sent`). The box then sends `state` with `holder` null. This frees the box when an app was killed or lost its network and never sent `release`.

A short press on the box does one thing, in this order: it confirms a pairing that waits for it; else it pauses a running or stalled run; else it sends `event` to the holder when a wait with a `wait_id` is set. Otherwise it does nothing.

The holder is one running app, not only one key. A window and a command-line tool can share a key, so `holder_id` (random per process) tells them apart. Only the holder gets button events.

## Reconnect

After a reconnect the app sends `state`. If `run_id` matches the run it was sending, it sends chunks from `chunk_next`. A chunk that the box already has is answered with ok and `"duplicate":true`.

The box sends each `want` once. A `want` that went to a connection that is dead now is not sent again. So the app does not wait for a `want` after a reconnect: it reads `state` and sends `chunk_next` itself. This also holds after `start` or `resume` on a new connection, and after a request whose answer never came. When both slots are full, that chunk gets `state`, and the box sends `want` when a slot is free.

## Versions

Both sides name the versions they speak in the intro. They use the highest common one. If there is none, the box answers with status 1 and its list, and the app tells the person which side to update.

The protocol number is also in `hello` as `protocol`. A new version that an older side cannot read gets a new version number. The `kind` `file` is reserved for later. Version 1 only knows `stream`.
