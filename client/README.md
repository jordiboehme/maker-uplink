# maker-uplink-client

This crate talks to a Maker Uplink box. The box is an ESPHome device that drives a cutting plotter over USB. The crate is the client side of the protocol in `docs/protocol.md`.

It holds the wire format, the encrypted connection, pairing, sending a run in chunks, and finding boxes with mDNS. It also has a fake box for tests and a small command line tool called `uplink`.

Licence: MIT OR Apache-2.0. See `LICENSE-MIT` and `LICENSE-APACHE`.

## The uplink command

Build it with the `cli` feature. All commands below run in the `client` folder.

```
cargo run --features cli --bin uplink -- help
```

Commands:

- `uplink list` looks for boxes on the network for 4 seconds.
- `uplink pair <addr>` pairs with a box and prints the key as JSON.
- `uplink state <addr> --key <file>` shows what the box is doing.
- `uplink send <addr> --key <file> <run-file>` sends a run and follows it.
- `uplink stop <addr> --key <file>` stops the run on the box.
- `uplink fake [addr]` runs a fake box. The default address is 127.0.0.1:6060.

An address is `host:port`. Without a port, 6060 is used.

### Against the fake box

Open two terminals. In the first one start the fake box:

```
cargo run --features cli --bin uplink -- fake
```

Type `l` and Enter for a long press. That opens the pairing window. Type `p` and Enter for a short press. Type `q` and Enter to quit.

In the second terminal pair, then ask for the state and send a file:

```
cargo run --features cli --bin uplink -- pair 127.0.0.1:6060 > key.json
```

Now press `p` and Enter in the first terminal to confirm. Then:

```
chmod 600 key.json
cargo run --features cli --bin uplink -- state 127.0.0.1:6060 --key key.json
cargo run --features cli --bin uplink -- send 127.0.0.1:6060 --key key.json my-run.gpgl
```

### Against a real box

Find the box with `uplink list`, or use the address that you know. Hold the button on the box for 5 seconds to open the pairing window. Then run `uplink pair <addr> > key.json` and press the button once. Use the key file for all other commands.

The key file holds a secret. Keep it private. `uplink` warns when other users can read it.

`uplink send` holds the box, loads the run, starts it, shows the progress and lets go of the box at the end. It exits with 0 when the run is done and with 1 when it fails. If the connection drops, it stops with a message. It does not reconnect. Use `uplink state` to see what the box does.

## Tests

```
cargo test --all-features
```
