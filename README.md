# Simple Cat API

Simple Cat exposes its chess engine through a stateless HTTP/JSON API. Send a position or a sequence of moves to get the side-to-move evaluation, its positional goal, and a searched move with a principal variation. The API uses the same planner as the game bot. Candidate moves describe the plan. The search compares legal replies and can select a different move for tactical reasons.

## Run locally

Python 3.11 or later is required. Install the project and run:

```sh
python -m pip install .
python -m chess_engine.api
```

The server listens on `http://127.0.0.1:8796` by default. Change the port with `--port`. The Python search core runs from the installed package. The optional C++ core can be built from a source checkout with a C++17 compiler using `python native/build.py`. Restart the server after building. Set `SIMPLE_CAT_BACKEND=python` to select the portable implementation explicitly.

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
| `max_depth` | Search depth from 1 to 64 plies. The default is 64. Applies to `/v1/analyze`. |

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
- `search` appears on `/v1/analyze`. It contains `best_move`, `score`, `variation`, `depth`, `nodes`, `elapsed_ms`, and `stopped`. `best_move` and each variation entry contain UCI and SAN strings. A time-limited search can set `stopped` and return the last completed result or a legal fallback at depth zero. On terminal positions `search` is `null`.

Errors include `request_id` and an `error` object containing `code` and `message`. HTTP `400` means invalid input, `413` means the request exceeded 32 KiB, and `415` means the content type was incorrect. At most two calculations run concurrently per process. A busy server replies with `429` and `Retry-After`.

## Remote access

The default server accepts tokenless requests from the same computer. To accept remote requests, set the `SIMPLE_CAT_API_TOKEN` environment variable to a strong random token of at least 24 printable ASCII characters without spaces, and select the interface with `--host`. Send `Authorization: Bearer <token>` with each request, including health checks. Use HTTPS at your reverse proxy to protect client requests and credentials in transit. A missing or invalid token receives `401`.

## Tests and license

```sh
python -m pip install '.[test]'
python -m unittest discover -s tests -p test_api.py -v
```

Simple Cat is licensed under GPL-3.0-or-later. See [LICENSE](LICENSE) and [THIRD_PARTY.md](THIRD_PARTY.md) in the source distribution.
