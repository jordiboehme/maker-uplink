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
| version | 1 | The chosen version. 0 when the status is not 0 |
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

When more than one status fits, the box checks in this order and answers the first that fits: no common version (1), more than 4 connections (4), pairing window closed (3), another pairing connection is open (4), unknown key (2). A refused connection does not count toward the 4.

After status 0 the app sends the first handshake message at once. When the whole message has not come 5 s after the intro, the box closes the connection. A connection in the handshake counts toward the 4, so this keeps someone who knows a key id from holding the places for long (see the residual risks under Pairing).

The box closes the connection without an answer when the app intro is not valid: the magic is not `MKUP`, n is 0 or above 8, or the versions are not strictly ascending (each one higher than the one before, so no version twice).

Vectors: `docs/vectors/intro.json`.

## Noise

The handshake is `Noise_NNpsk0_25519_ChaChaPoly_SHA256`. The app is the initiator.

- Prologue: ASCII `maker-uplink/1`, then the app intro bytes, then the box intro bytes.
- PSK: the app's paired key (32 bytes). For key id zero (pairing) the PSK is SHA-256 of the ASCII text `maker-uplink pairing v1`. That is `1b35f146135d6de6b7c7b6d5a46a6e90c562d31d319070eb1138a3527cf34e58`.
- Handshake payloads are empty.

The pairing PSK is public. A pairing connection is encrypted, but not secret from someone who is on the network during the pairing window. See the residual risks under Pairing.

Vectors: `docs/vectors/handshake.json`, with fixed ephemeral keys, made by snow.

## Frames

Every handshake message and every transport message is sent as a u16 length, then that many bytes. The first handshake message goes from the app, the second from the box. After the handshake, each transport message is one encrypted frame.

The transport plaintext starts with a kind byte:

| Kind | Meaning |
|---|---|
| `0x01` | JSON: one UTF-8 JSON object |
| `0x02` | Chunk data: raw bytes |

The plaintext is at most 65519 bytes, so a data frame carries at most 65518 data bytes. (The Noise limit is 65535 bytes per message; 16 bytes are the authentication tag.)

Data frames come only right after a `chunk` request. The rules:

- A `chunk` with `packed_size` p is followed by exactly `ceil(p / 65518)` data frames.
- Every data frame is full (65518 data bytes), except the last, which holds the rest. So no data frame is empty. The app never sends an empty data frame.
- The box counts frames, not bytes. It always reads all of them before it answers, whatever the answer is (`chunk_check`, `state`, `bad_request` or any other). So the stream stays in step.
- A frame with the wrong size makes the chunk fail its check (`chunk_check`).
- A JSON frame where a data frame must come, or a data frame that does not follow a `chunk`, ends the connection.
- A plaintext without a kind byte, or with a kind byte other than `0x01` and `0x02`, ends the connection.

Vectors: `docs/vectors/frames.json`. A frame there lists the payload and the plaintext (kind byte plus payload). The encryption is not in the vectors, because it depends on the keys of a live handshake.

## Requests and answers

Every message from the app has `type` and `req`. `req` is a u32, starts at 1 and grows on each request of a connection.

The box answers each request with one of:

- `{"type":"ok","req":n, ...}`
- `{"type":"error","req":n,"code":"...","message":"..."}`

Error codes: `bad_request`, `unknown_type`, `state`, `busy`, `not_holder`, `chunk_check`, `run_check`, `kind`, `unknown_run`, `update`, `kem`.

Unknown fields are ignored on both sides. The `message` text is for people. Code must use `code`.

A message whose `req` is missing or is not a u32 gets `bad_request` with `req` 0. A message that is not a JSON object gets the same.

Strings in requests are short. Each string is at most 256 bytes (UTF-8) and has no NUL character. `ek` may have up to 4096 bytes. `actions` has at most 16 entries. These limits hold for the fields `type`, `run_id`, `app_name`, `kem`, `ek`, `job_id`, `job_name`, `holder_id`, `holder_name`, `name`, `kind`, `sha256`, `wait_id`, `job`, `step`, `action` and `actions` in every request, also where the request does not use the field. A request that breaks them gets `bad_request`. So a `state` with all its strings always fits in one frame.

The box ends the connection when it cannot read a JSON frame: it is not JSON, it is nested deeper than 10 levels, or reading it needs more than 16 KiB. Unknown fields are skipped while reading, so they never count toward that. The box does not look closely at what it skips, so some broken JSON gets `bad_request` instead. The 10 levels and the 16 KiB are rules of the box. The fake box in the client crate does not have them.

## Keepalive

The app sends a request at least every 10 s. When it has nothing else to send, it sends `state`. The box closes a connection after 30 s without a frame from the app. The 30 s start when the connection opens. The app intro and every whole frame start them again. A part of a frame does not; this is a rule of the box, the fake box in the client crate does not have it. Between the intro and the first handshake message the limit is 5 s, not 30 s (see Intro). The app treats a connection as dead after 30 s without a frame from the box. While the app writes a chunk, the box sends nothing until it has read all of it, and the app cannot send `state` in the middle of the data frames. So the app counts the 30 s from the later of the last frame from the box and the moment its last data frame went out. Other writes (a keepalive `state`, for example) do not count, because a short write goes into the socket buffer even when the box is gone. Both sides keep their TCP buffers small, at most 64 KiB: the app its send buffer, the box its receive window. Otherwise many data frames can still wait in a buffer when the app's last write ends, and on a slow link the box needs more than 30 s to read them. `state` works on every connection, also on a pairing connection.

The box keeps at most 256 KiB of messages waiting for one app. When a message would go past that, the box closes that connection: the app does not read what the box sends. This is a rule of the box. The fake box in the client crate does not have it.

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

`paired` and `pair_failed` are the last messages of a pairing connection: the box closes it right after it sent one of them. It also closes every pairing connection when the window ends: after 2 minutes (a pair that waits gets its `pair_failed` with `timeout` first), after a pairing worked, and on a 15 s press (a pair that waits gets its `pair_failed` with `closed` first). An app that wants to pair again opens a new pairing connection in a new window.

The key itself never travels.

### App requests

- **`state`**: answer ok with `state`.
- **`pair`** `{"app_name","kem":"ML-KEM-1024","ek":<base64 of the app's fresh ML-KEM encapsulation key>}`. Only on a pairing connection. Answer ok, then the pairing pushes. A missing or unknown `kem`, or an `ek` that fails the FIPS 203 encapsulation key check, gets `kem`. There is no pairing without ML-KEM. A second `pair` while one waits for the press gets `state`. `pair` on a keyed connection gets `bad_request`. A missing `app_name`, or a field of the wrong type, gets `bad_request` first. Then the box checks in this order: `kem`, then `ek` (both get `kem`), then a pair that waits (`state`). Then it answers ok and sends one push: `pair_failed` with `full` when it has 8 keys, else `pair_failed` with `closed` when the window is closed, else `pair_wait`. The pairing window is 2 minutes from the long press. The window closes after a pairing worked. When the window closes while a pair waits, that app gets `pair_failed` with `timeout`. After `paired` or `pair_failed` the box closes the pairing connection (see the pairing pushes). When the pairing connection closes, its pair no longer waits. The box keeps up to 8 keys. A 9th pairing gets `pair_failed` with `full` at once.
- On a pairing connection every request except `state` and `pair` gets `bad_request`. A type that the box does not know gets `unknown_type` on every connection.
- **`unpair`**: answer ok. The box deletes the key of this connection and closes it. It also closes every other connection that uses this key.
- **`hold`** `{"job_id","job_name","holder_id","holder_name","take_over":bool}`: answer ok, or `busy`. `holder_id` is random per running app (per process). The same `holder_id` may hold again after a reconnect. `holder_id` must not be empty; an empty one gets `bad_request`. `take_over` is optional and false when it is missing. With `true` the app takes the box from another holder; see Holding for when the box allows that.
- A `busy` answer (to `hold`, `upload` and so on) has two more fields: `holder` `{"job_id","job_name","holder_name"}`, and `away_s`: the seconds since the holder last had a connection that held the box, or null while it has one. An app shows them to the person, and warns that material may still be on the mat.
- **`release`** `{"job_id","holder_id"}`: answer ok, or `not_holder`. An empty `holder_id` gets `bad_request`. A release also clears the wait (`waiting`). When nobody holds the box, `release` answers ok.
- **`upload`** `{"run_id","name","kind":"stream","size","sha256","chunks"}`: answer ok. Needs the hold, the state `idle` or `done`, and a connected plotter. Without a plotter (also in `no_machine`, or in `done` after a restart before the plotter is back) the answer is `state`, and its message says that the plotter is missing. When another app holds the box, the answer is `busy` with `holder`. When nobody holds it, the answer is `not_holder`. A `kind` other than `stream` gets `kind`. `size` and `sha256` are of the whole raw run. `sha256` is 64 hex characters, and `size` and `chunks` are above 0; anything else gets `bad_request`. A run id that was started before gets `state`; each run needs a new id. The box remembers at least the last 16 run ids that were started since the box started, and the one in flash. After a restart it knows only the one in flash. In `done` an upload starts loading again.
- **`chunk`** `{"run_id","index","size","packed_size","sha256"}`, followed by `ceil(packed_size / 65518)` data frames (kind `0x02`) that together hold the packed bytes (see Frames). The box reads all the frames first. A `chunk` without a number in `packed_size` gets `bad_request` and the box reads no frames; a data frame after it ends the connection. Then it answers in this order:
  1. A missing field, or a `sha256` that is not 64 hex characters, gets `bad_request`. A `run_id` that is not the box's run gets `unknown_run`.
  2. An index at or past `chunks` (from `upload`) gets `bad_request`.
  3. An index that is already stored or sent gets ok with `"duplicate":true`, and the data is discarded.
  4. A run that is over, or that waits to fail after a bad chunk, gets `state`.
  5. An index that is not `chunk_next` gets `state`.
  6. A chunk that comes while both slots are full gets `state`; the app waits for `want`. The box counts the slots when the `chunk` request comes, before its data frames. When no slot was free then, the answer is `state`, also when a slot became free during the data frames. When two connections send the same chunk at once, the chunk is stored once. The other connection gets ok with `"duplicate":true`, or `state` when it had no slot and ends before the chunk is stored. This is a rule of the box. The fake box in the client crate counts the slots at the end.
  7. The chunk check (see Chunks). It answers ok, or `chunk_check`.

  When the check fails before the start, the run is dropped and the state is `idle` with the reason `chunk_check`. When it fails after the start, the run fails at the chunk boundary before the bad chunk: the chunk that is being sent (it was checked) finishes, nothing after it is sent, not even `H`, and the run is `failed` with the reason `chunk_check`. "Finishes" means the plotter accepted every byte of it: the run is `failed` only then, and until then the state stays as it was. When no checked chunk is left to send (the run is stalled, or was paused while stalled), it fails as soon as the plotter accepted the bytes it already has, which can be at once. Otherwise a paused run stays paused; after `resume` it finishes its chunk and fails. From the bad chunk on, `chunk_next` is null, the box sends no `want` for this run and every further `chunk` of it gets `state`.
- **`start`**, **`pause`**, **`resume`**, **`stop`**, each with `{"run_id"}`: answer ok. Repeating one on the same run has no second effect and still answers ok. `start` needs the state `loaded`. Before the start the box asks the plotter's status once; when the plotter is not ready, `start` gets `state` and the run stays `loaded`. A run id can be started once. Only the holder may start and resume; any other app gets `state`. Any app may pause and stop. `pause` works in `running` and `stalled`. The state is `paused` at once. No new command starts, but a command that the plotter took in part is finished. `stop` on a loaded run that was not started drops it: the state is `idle` with the reason `stopped`. When the box has no run, these get `state`. A `run_id` that is not the box's run gets `unknown_run`. The same holds for `reset_done` and `machine_stopped`.
- **`reset_done`** `{"run_id"}`: the person reset the plotter with its own button. Allowed in `failed` or `stopped`, and only after the box saw the plotter disconnect and connect again since the run ended, and while it is connected. The box keeps this mark in flash once it saw both. A disconnect alone is not kept: after a restart the box must see the disconnect again. Then the state is `idle`. Otherwise the answer is `state`. Any connection may send it, no hold needed. A repeat of a reset that worked answers ok and has no second effect, until the next upload or restart. In any other `idle` the answer is `state`.
- **`machine_stopped`** `{"run_id"}`: the person says the plotter stopped moving. In `sent` the state becomes `done`. Elsewhere the answer is `state`. Any connection may send it, no hold needed. A repeat answers ok and has no second effect.
- **`waiting`** `{"wait_id":str|null,"job","step","actions":[str]}`: sets or clears what the person should do next. With `wait_id` null and `actions` empty it clears the wait: `waiting` in `state` is null. Anything else replaces the wait that was set. Holder only: any other connection gets `not_holder`. A new wait starts the button's dead time (see Holding).
- **`update`** `{"action":"check"|"install"}`: answer ok with `{"available":str|null}`. `install` during `loaded`, `running`, `stalled`, `paused` or `sent` gets `update`. Another `action` gets `bad_request`.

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
| running, stalled, paused, sent | write error (reason `write_error`), or plotter unplugged (reason `unplugged`) | failed: nothing more is sent. A box that cannot go on by its own fault (for example out of memory) fails the same way with the reason `box_error` |
| idle, loaded, done | plotter unplugged | no_machine. A loaded or loading run is dropped, with the reason `unplugged` |
| no_machine | plotter plugged in | idle |
| running | next chunk not there at a chunk boundary | stalled |
| stalled | the chunk arrived and was checked | running |
| running, stalled, paused | a chunk fails its check | failed at the chunk boundary before the bad chunk: the chunk that is being sent finishes, nothing after it is sent, not even `H`. The run is `failed` when the plotter accepted every byte of that chunk. With no checked chunk left to send (stalled, or paused while stalled) it fails as soon as the plotter accepted what it already has. Otherwise paused stays paused until `resume`, then finishes its chunk and fails |
| running, stalled, paused | the whole run fails its check (`run_check`, when the last chunk arrives) | failed at once, like a write error: nothing more is sent |
| running | last command accepted | sent |
| sent | plotter ready, or `machine_stopped` (the person says it stopped) | done |
| failed, stopped | the box saw the plotter disconnect and connect again, and then `reset_done` (the person confirmed in the app that they reset it with its own button) | idle |

Also:

- A loaded run that is not started within 60 s goes back to `idle` with the reason `not started`.
- The box keeps the active run id and the last result in flash. After a power loss in a started run it comes back as `failed` with the reason `interrupted`. A run that was not started yet (loading or loaded) comes back as `idle` with the reason `interrupted`; it is dropped. It never goes on by itself. `failed`, `stopped` and `done` survive a restart. Other states come back as `no_machine` and then `idle` when the plotter connects. The run id, name, `bytes_total` and `chunks_total` stay in `state` until the next upload.
- A started run that is not streamed needs no network. When the app comes back it sends `state` and gets the state or the result. The result is kept until the next upload.

## Chunks

A run is sent in chunks, so a run can be bigger than the memory of the box. The box keeps two chunks (two slots).

Commands are split by the framing rule `gpgl`: `ESC` (0x1b) plus one byte is a command. Otherwise a command is the bytes up to and including ETX (0x03). A run that ends inside a command cannot be sent. The longest command is 65536 bytes, ETX included, for every driver.

How to cut a run:

1. Chunks hold whole commands. Add commands to a chunk, greedily, while the chunk stays at most `chunk_max_bytes` raw.
2. If the raw-deflate size of a chunk is above `slot_bytes`, split the chunk in two at the command boundary nearest its middle. Repeat until every part fits. When two command boundaries are equally near the middle, the earlier one is used. A single command that is still above `slot_bytes` when packed cannot be sent. That is an error in the client.
3. A single command above `chunk_max_bytes`, or above 65536 bytes (ETX included), cannot be sent. That is an error in the client. The 65536 bytes hold for every driver.
4. Compress each chunk on its own as raw deflate (RFC 1951, no zlib header). The box can then unpack a chunk without the one before.
5. The chunk `sha256` is of the raw (unpacked) bytes. The run `size` and `sha256` (in `upload`) are of the whole raw run.

### The chunk check

Before any byte of a chunk reaches the plotter, the box checks it. A chunk fails its check (`chunk_check`) when any of these is not true:

1. `packed_size` is at most `slot_bytes`, and `size` is above 0 and at most `chunk_max_bytes`.
2. The data frames follow the frame rules (see Frames) and hold exactly `packed_size` bytes.
3. The packed bytes unpack as raw deflate to exactly `size` bytes. The box stops unpacking after `size` bytes, so a chunk cannot make it unpack more. The packed bytes end where the deflate stream ends; extra bytes fail.
4. The SHA-256 of the raw bytes is `sha256`.
5. The raw bytes are whole commands by the framing rule. A chunk that ends inside a command fails. Each command is at most 65536 bytes (ETX included), for every driver.
6. Every command is on the driver's allow-list. The list belongs to the driver. For `silhouette-gpgl` it never has a command that starts with `FB` or `TB72`: both change the plotter's calibration for good. The list itself follows FlatCraft's GPGL facts (`docs/protocol/driving.md` and `docs/protocol/gpgl.md`, section "Safety allowlist", in the FlatCraft repository).
7. For `silhouette-gpgl`: the last chunk of the run ends with `H` and ETX.

The `test` driver has no allow-list and no `H` rule: it refuses only chunks that fail points 1 to 5. The fake box in the client crate checks points 1 to 5 for every driver. For `silhouette-gpgl` it checks only the `FB` and `TB72` part of point 6, and point 7.

Vectors: `docs/vectors/chunks.json`. `boundaries` are byte offsets into the run, end exclusive. The vectors give the raw bytes and their hashes. They do not give compressed bytes, because different deflate encoders give different bytes.

## Loading and streaming

A run is `loaded` when chunks 0 to `min(2, chunks) - 1` have arrived and were checked. With 1 or 2 chunks, everything is on the box before the start.

With 3 or more chunks the run is streamed. After `start` the box sends `want` for each free slot. A slot is free when the plotter accepted the last command of its chunk. When the box reaches the end of a slot and the next chunk is missing, the state is `stalled` until it arrives. There is no timeout. The plotter just waits. Stop always works.

The last chunk must end with `H` and ETX for the driver `silhouette-gpgl` (see The chunk check). The box checks the whole-run hash when the last chunk arrives. A mismatch fails the run with the code `run_check`. For a streamed run that can be after the knife has moved. The chunk hashes have already caught a broken chunk before it was sent.

## Pairing

The person opens the pairing window with a long press (5 s) on the box. It stays open for 2 minutes. The box keeps up to 8 keys. A short press on the box confirms the pairing. A 15 s press removes every key and closes every keyed connection at once. So a lost laptop loses its access, also in a session that is open. The 15 s press also closes the pairing window. A pair that waits for the press gets `pair_failed` with `closed`. Then the box closes every pairing connection too.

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

`h` is the Noise handshake hash of the pairing connection. In the Rust crate `snow` that is `get_handshake_hash()`. In noise-c it is `noise_handshakestate_get_handshake_hash()`, called before the split. The box core uses noise-c directly.

To read the key, an attacker has to break both X25519 and ML-KEM. Later connections use this key as the Noise PSK, so recorded sessions stay safe if X25519 falls.

The app's `pair` call returns only after a keyed connection with the new key worked. When that check connection fails, the box may have stored the key anyway. The app cannot send `unpair` for it, because no connection with that key works. The key then stays on the box and uses one of its 8 places, until the person removes all keys with a 15 s press on the box.

Vector: `docs/vectors/pairing.json`. It has fixed seeds, so every implementation must give the same `ek`, `ct`, `ss` and `key`.

### Residual risks

1. An attacker who is active on the network during the 2-minute window can still step in. Only a pairing code on a screen would close that. That is an idea for later.
2. Normal sessions get forward secrecy from X25519 only. Someone who records them and later steals the key from the box or the app could read them once X25519 falls.
3. The C code of mlkem-native on the ESP32-S3 (Xtensa) assumes constant-time 32-bit multiplication. This is not proven for that core. The box only encapsulates, once per pairing, so the exposure is small.
4. The key id travels in plain text in the intro. Someone on the network who saw it can open connections with it. They get no further than the handshake, but each one holds one of the 4 places for up to 5 s, and they can do it again and again. So they can keep apps away from the box, but they cannot read or send anything.

## Holding

A job holds the box from its first run to its last. Other paired apps see `busy` with the job's name. They may pause and stop, but not start or resume. The holder sends `release` at the end of the job.

The hold belongs to the `holder_id`, not to a connection. It lasts across a disconnect until `release`, or until another app takes it over (see below). A hold never ends by itself. A new connection sends `hold` again with the same `holder_id`; the box accepts it while the hold is still that `holder_id`'s. Until then, on that connection, `start` and `resume` get `state`, `upload` gets `busy`, `waiting` gets `not_holder`, and events do not come. `chunk`, `state`, `pause`, `stop`, `reset_done` and `machine_stopped` need no hold.

An app that was killed or lost its network may never send `release`. Then another app may take the box over: it sends `hold` with `"take_over":true`. The box allows that only when both are true:

- The holder has had no connection that holds the box for 30 minutes. A connection holds the box after its `hold` worked, until it closes.
- No run is active: the state is not `loaded`, `running`, `stalled`, `paused` or `sent`.

Before that time, or while a run is active, `take_over` gets `busy`, like a `hold` without it. Every `busy` answer has `holder` and `away_s` (see `hold`), so the app can tell the person who holds the box and for how long it was away, and warn that material may still be on the mat. After a take-over, the new app is the holder, the wait (`waiting`) is cleared, and the old holder gets `busy` when it comes back.

A short press on the box does one thing, in this order: it confirms a pairing that waits for it; else it pauses a running or stalled run; else it sends `event` to the holder when a wait with a `wait_id` is set. Otherwise it does nothing.

For the first second after a wait begins (a `waiting` that sets or replaces a wait), a press does nothing for that wait: it sends no `event`. So a late double press starts nothing. A press that pauses a run or confirms a pairing works as always. This is a rule of the box. The fake box in the client crate does not have it.

The holder is one running app, not only one key. A window and a command-line tool can share a key, so `holder_id` (random per process) tells them apart. Only the holder gets button events.

## Reconnect

After a reconnect the app sends `state`. If `run_id` matches the run it was sending, it sends chunks from `chunk_next`. A chunk that the box already has is answered with ok and `"duplicate":true`.

The box sends each `want` once. A `want` that went to a connection that is dead now is not sent again. So the app does not wait for a `want` after a reconnect: it reads `state` and sends `chunk_next` itself. This also holds after `start` or `resume` on a new connection, and after a request whose answer never came. When both slots are full, that chunk gets `state`, and the box sends `want` when a slot is free.

## Versions

Both sides name the versions they speak in the intro. They use the highest common one. If there is none, the box answers with status 1 and its list, and the app tells the person which side to update.

The protocol number is also in `hello` as `protocol`. A new version that an older side cannot read gets a new version number. The `kind` `file` is reserved for later. Version 1 only knows `stream`.
