# jellyfish API

jellyfish exposes its chess engine through a stateless HTTP/JSON API. The Rust server uses Axum for HTTP, Shakmaty for chess rules and notation, and the same C++ search core as the game bot. Send a position or a sequence of moves to get the side-to-move evaluation, a positional goal, and a searched move with a principal variation. Candidate moves describe the plan. The search compares legal replies and can select a different move for tactical reasons.

## Run locally

Build the native chess library once from the source checkout. This step uses Python 3.11 or later and a C++17 compiler. With GCC or Clang on `PATH`, run:

```sh
python native/build.py
cargo run --locked --release --manifest-path rust-api/Cargo.toml
```

The Rust server was tested with Rust 1.100.1. On Windows, the native build script also supports a local Zig installation at `tools/cpp-toolchain/ziglang`. In the API repository, install it with `python -m pip install --target tools/cpp-toolchain -r requirements-build.txt`.

The server listens on `http://127.0.0.1:8796` by default. Change the port with `--port`, or set `--engine-dir` to a trusted directory containing the native library and `build.json`. The server verifies the library checksum and ABI at startup. After building, `python -m chess_engine.api` remains available as a launcher for the release Rust binary in the checkout.

## Requests

| Method and path | Response |
| --- | --- |
| `GET /v1/health` | Service status and API version |
| `POST /v1/plan` | Position, static evaluation, and positional plan |
| `POST /v1/analyze` | Plan plus best move, score, principal variation, and search statistics |

Send `Content-Type: application/json` with every POST request.

| JSON field | Accepted values |
| --- | --- |
| `fen` | A six-field FEN for standard chess or `"startpos"`, the default |
| `moves` | Up to 512 legal moves from that position as UCI or SAN strings. The default is `[]`. Replay preserves repetition history. |
| `request_id` | An optional printable string of 1–64 characters. The API echoes it or generates an ID. |
| `time_ms` | Search time from 50 to 10,000 milliseconds. The default is 1,000. Applies to `/v1/analyze`. |
| `max_depth` | Maximum search depth from 1 to 95 plies. Send `null` for Auto, or omit the field to use 64. Applies to `/v1/analyze`. |

```sh
curl -sS http://127.0.0.1:8796/v1/analyze \
  -H 'Content-Type: application/json' \
  -d '{"request_id":"opening-001","moves":["e4","e7e5"],"time_ms":1000,"max_depth":8}'
```

On Windows PowerShell, the same request can be sent with:

```powershell
Invoke-RestMethod -Uri http://127.0.0.1:8796/v1/analyze -Method Post `
    -ContentType application/json `
    -Body '{"request_id":"opening-001","moves":["e4","e7e5"],"time_ms":1000,"max_depth":8}'
```

## Responses

`POST /v1/plan` with `{"fen":"7k/8/8/4P3/8/8/8/K7 w - - 0 25","request_id":"endgame-001"}` returns a plan like this. The example shows just the plan and the request ID:

```json
{
  "request_id": "endgame-001",
  "plan": {
    "goal": "advance_passed_pawn",
    "description": "Advance a passed pawn toward promotion.",
    "candidates": [{"uci": "e5e6", "san": "e6"}]
  }
}
```

- `position` contains the resulting `fen`, `turn`, `in_check`, `result`, and `termination`. An ongoing game has `null` for `result` and `termination`. The API treats claimable draws as terminal, as the playing bot does.
- `static_evaluation` gives the engine score from the side to move before search. Scores are `{"type":"cp","value":35}` in centipawns or `{"type":"mate","plies":3,"winner":"white"}`. Positive centipawn scores favor the side to move. Mate distances count half-moves.
- `plan` gives one strategic goal and up to five legal candidates. Its candidates can be empty in tactical positions. On terminal positions `plan` is `null`.
- `search` appears on `/v1/analyze`. It contains `best_move`, `score`, `variation`, `depth`, `max_depth`, `nodes`, `elapsed_ms`, and `stopped`. `depth` is the last completed iteration in plies, and `max_depth` is the requested limit or `null` for Auto. `best_move` and each variation entry contain UCI and SAN strings. Time limits, a forced mate, and stable lines can end the search early. A time-limited search can set `stopped` and return the last completed result or a legal fallback at depth zero. On terminal positions `search` is `null`.

Errors include `request_id` and an `error` object containing `code` and `message`. HTTP `400` means invalid input, `408` means the body took more than five seconds to arrive, `413` means the request exceeded 32 KiB, and `415` means the content type was incorrect. The server admits up to sixteen simultaneous body reads and two analysis jobs per process. A busy server replies with `429` and `Retry-After`. Every move in the native search result is independently replayed and validated in Rust before it is returned.

## Remote access

The default server accepts tokenless requests from the same computer. To accept remote requests, set the `JELLYFISH_API_TOKEN` environment variable to a strong random token of at least 24 printable ASCII characters without spaces, and select the interface with `--host`. Send `Authorization: Bearer <token>` with each request, including health checks. Use HTTPS at your reverse proxy to protect client requests and credentials in transit. A missing or invalid token receives `401`.

## Tests and license

```sh
cargo test --locked --manifest-path rust-api/Cargo.toml
python -m unittest discover -s tests -p test_rust_api.py -v
```

jellyfish is licensed under GPL-3.0-or-later. See [LICENSE](LICENSE) and [THIRD_PARTY.md](THIRD_PARTY.md) in the source distribution.
