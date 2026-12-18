# foundationdb-tidepool

Tidepool — the MMO server challenge's fishing game — on FoundationDB.

The world's state is FoundationDB keys. A player's position, the entity rows and the USE balances live in
the database under the `("tidepool", kind, id)` tuple subspace, so the authority is a FoundationDB
application: strict serializability across processes, and the rows are readable by anything else that opens
the cluster.

## What is here

| | |
|---|---|
| `layers/tidepool/game` | the game: the server, the bot, the browser client, the core's rules |
| `layers/tidepool/fdb` | the FoundationDB layer: the world's rows, block transactions, the conflict ranges |
| `layers/tidepool/morton` | the key space: Morton-coded positions, generated from the Lean specs |
| `layers/tidepool/game/web` | the client, which speaks the frame stream over a WebSocket |

## Running it

    ./install.sh     # once, as root
    ./build.sh       # fdbserver, fdbcli, tidepool_bot, ws_bridge
    ./run.sh         # a single-node memory database, then the game on PORT (default 7000)

`run.sh` starts FoundationDB with the memory engine, configures it single-node, and starts the game server
on `PORT..PORT+15`. The world is in that database.

## The browser

` web/index.html` is the client. The challenge's bridge serves it at `/` and the game connection at
`/ws` on the same host and port; `layers/tidepool/game/web/ws_bridge.cpp` is a standalone version of that
bridge for running outside the challenge's harness — it terminates WebSocket on one TCP port through
FoundationDB's own listener and forwards the frame stream to the game's UDP port untouched.

## Gall's law

The system started as the simplest thing that worked: a UDP server on 16 ports answering HELLO, with the
world in one FoundationDB transaction per tick. Everything else — the Morton key space, the block
transactions and their conflict ranges, the WebSocket bridge, the scaling harness — was added on top of
that, and each addition is a layer that can be read on its own.
