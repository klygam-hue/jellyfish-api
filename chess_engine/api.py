# SPDX-License-Identifier: GPL-3.0-or-later
"""Stateless HTTP/JSON interface for the jellyfish chess engine."""

import argparse
import hmac
from ipaddress import ip_address
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
from uuid import uuid4

import chess
from starlette.applications import Starlette
from starlette.concurrency import run_in_threadpool
from starlette.exceptions import HTTPException
from starlette.middleware import Middleware
from starlette.middleware.base import BaseHTTPMiddleware
from starlette.requests import Request
from starlette.responses import JSONResponse
from starlette.routing import Route

from . import BOT_NAME
from .evaluation import evaluate
from .native_search import create_engine
from .position import parse_move, validated_board
from .search import MATE, MATE_THRESHOLD, SearchLimits
from .strategy import plan_position
from .thinking import plan_thinking

MAX_BODY = 32 * 1024
MAX_MOVES = 512
GOALS = {
    "develop": "Develop minor pieces, occupy the center, or castle.",
    "block_passed_pawn": "Block an advanced opposing passed pawn.",
    "advance_passed_pawn": "Advance a passed pawn toward promotion.",
    "knight_outpost": "Occupy a stable, pawn-supported knight outpost.",
    "open_file": "Move a rook onto an open or semi-open file.",
    "improve_activity": "Improve the placement of a piece.",
    "tactics": "Resolve an immediate check or calculate a promotion.",
    "none": "Evaluate the legal continuations.",
}


class InvalidInput(ValueError):
    """An invalid request with a client-facing English message."""


def _board(data):
    fen = data.get("fen", "startpos")
    if not isinstance(fen, str) or len(fen) > 160:
        raise InvalidInput("fen must be 'startpos' or a six-field FEN string.")
    if fen == "startpos":
        board = chess.Board()
    else:
        if len(fen.split()) != 6:
            raise InvalidInput("fen must have all six fields.")
        try:
            board = validated_board(fen)
        except ValueError:
            raise InvalidInput("fen is not a valid standard chess position.") from None
        # The C++ board stores the game ply in sixteen bits.
        if board.fullmove_number > 32000 or board.halfmove_clock > 255:
            raise InvalidInput("FEN move counters exceed the engine's supported range.")
    moves = data.get("moves", [])
    if not isinstance(moves, list) or len(moves) > MAX_MOVES:
        raise InvalidInput(f"moves must be a list of at most {MAX_MOVES} SAN or UCI strings.")
    for index, text in enumerate(moves):
        if not isinstance(text, str) or len(text) > 32:
            raise InvalidInput(f"moves[{index}] must be a SAN or UCI string of at most 32 characters.")
        if board.is_game_over(claim_draw=False):
            raise InvalidInput(f"moves[{index}] follows a completed game.")
        try:
            move = parse_move(board, text)
        except ValueError:
            raise InvalidInput(f"moves[{index}] is not a legal move in that position.") from None
        board.push(move)
    return board


def _score(board, value):
    if abs(value) >= MATE_THRESHOLD:
        winner = board.turn if value > 0 else not board.turn
        return {"type": "mate", "plies": MATE - abs(value), "winner": chess.COLOR_NAMES[winner]}
    return {"type": "cp", "value": value}


def _move(board, move):
    return {"uci": move.uci(), "san": board.san(move)}


def _respond(board, analyze, time_ms, max_depth):
    outcome = board.outcome(claim_draw=True)
    result = {
        "position": {"fen": board.fen(), "turn": chess.COLOR_NAMES[board.turn], "in_check": board.is_check(),
                     "result": outcome.result() if outcome else None,
                     "termination": outcome.termination.name.lower() if outcome else None},
        "static_evaluation": _score(board, (-MATE if board.is_checkmate() else 0) if outcome else evaluate(board)),
        "plan": None,
    }
    if analyze:
        result["search"] = None
    if outcome:
        return result

    plan = plan_position(board)
    ranked = sorted(plan.priorities, key=lambda move: (-plan.priorities[move], move.uci()))
    result["plan"] = {"goal": plan.goal, "description": GOALS[plan.goal],
                      "candidates": [_move(board, move) for move in ranked[:5]]}
    if analyze:
        budget = plan_thinking(board, time_ms / 1000)
        engine = create_engine(8)
        search = engine.search(board, SearchLimits(budget.cap, max_depth, soft_time_limit=budget.target),
                               book_hints={move: weight / 1000 for move, weight in plan.priorities.items()})
        variation = []
        replay = board.copy(stack=False)
        for move in search.pv:
            variation.append(_move(replay, move))
            replay.push(move)
        result["search"] = {"best_move": _move(board, search.move), "score": _score(board, search.score),
                            "variation": variation, "depth": search.depth, "nodes": search.nodes,
                            "elapsed_ms": round(1000 * search.elapsed, 2), "stopped": search.stopped}
    return result


def _loopback(host):
    if host == "localhost":
        return True
    try:
        return ip_address(host).is_loopback
    except ValueError:
        return False


def create_app(*, token=None):
    """Build the ASGI service with an optional bearer token on loopback."""
    if token is not None and (len(token) < 24 or not token.isascii() or not token.isprintable()
                              or any(character.isspace() for character in token)):
        raise ValueError("The API token must have at least 24 printable ASCII characters without spaces.")
    capacity = threading.BoundedSemaphore(2)

    def response(data, status=200, **headers):
        return JSONResponse(data, status_code=status, headers={"Cache-Control": "no-store", **headers})

    def failed(request_id, status, code, message, **headers):
        return response({"request_id": request_id, "error": {"code": code, "message": message}}, status, **headers)

    async def health(_request):
        return response({"engine": BOT_NAME, "api_version": "v1", "status": "ok"})

    async def position(request):
        request_id = uuid4().hex
        if request.headers.get("content-type", "").split(";", 1)[0].strip().lower() != "application/json":
            return failed(request_id, 415, "content_type", "Send Content-Type: application/json.")
        body = bytearray()
        async for part in request.stream():
            if len(body) + len(part) > MAX_BODY:
                return failed(request_id, 413, "too_large", "The JSON body exceeds 32 KiB.")
            body.extend(part)
        try:
            data = json.loads(body)
        except (ValueError, RecursionError):
            return failed(request_id, 400, "invalid_json", "Send a well-formed JSON object.")
        if not isinstance(data, dict):
            return failed(request_id, 400, "invalid_json", "Send a JSON object.")
        client_id = data.get("request_id", request_id)
        if not isinstance(client_id, str) or not 1 <= len(client_id) <= 64 or not client_id.isprintable():
            return failed(request_id, 400, "invalid_request", "request_id must be 1–64 printable characters.")
        request_id = client_id

        analyze = request.url.path.endswith("/analyze")
        time_ms, max_depth = data.get("time_ms", 1000), data.get("max_depth", 64)
        if analyze and (type(time_ms) is not int or not 50 <= time_ms <= 10000
                        or type(max_depth) is not int or not 1 <= max_depth <= 64):
            return failed(request_id, 400, "invalid_request", "time_ms must be 50–10000 and max_depth must be 1–64.")

        def analyze_position():
            # Keep the slot occupied until the worker finishes, even if a client disconnects.
            if not capacity.acquire(blocking=False):
                return failed(request_id, 429, "busy", "Two requests are already running.", **{"Retry-After": "1"})
            try:
                return response({"request_id": request_id, **_respond(_board(data), analyze, time_ms, max_depth)})
            except InvalidInput as exc:
                return failed(request_id, 400, "invalid_request", str(exc))
            finally:
                capacity.release()

        return await run_in_threadpool(analyze_position)

    async def http_error(_request, exc):
        return failed(uuid4().hex, exc.status_code, "http_error", str(exc.detail), **(exc.headers or {}))

    async def authorize(request: Request, call_next):
        if token is not None:
            scheme, _, supplied = request.headers.get("authorization", "").partition(" ")
            if scheme.lower() != "bearer" or not hmac.compare_digest(supplied.encode(), token.encode()):
                return failed(uuid4().hex, 401, "unauthorized", "A valid bearer token is required.",
                              **{"WWW-Authenticate": "Bearer"})
        elif not (request.client and _loopback(request.client.host) and _loopback(request.url.hostname or "")):
            return failed(uuid4().hex, 403, "loopback_only", "Configure a bearer token for remote access.")
        return await call_next(request)

    return Starlette(routes=[Route("/v1/health", health), Route("/v1/plan", position, methods=["POST"]),
                             Route("/v1/analyze", position, methods=["POST"])],
                     middleware=[Middleware(BaseHTTPMiddleware, dispatch=authorize)],
                     exception_handlers={HTTPException: http_error})


def main(argv=None):
    # Keep the existing command useful after building the Rust service in this checkout.
    binary_name = "jellyfish-api.exe" if os.name == "nt" else "jellyfish-api"
    binary = Path(__file__).resolve().parents[1] / "rust-api" / "target" / "release" / binary_name
    if binary.is_file():
        return subprocess.call([str(binary), *(sys.argv[1:] if argv is None else argv)])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8796)
    args = parser.parse_args(argv)
    token = os.environ.get("JELLYFISH_API_TOKEN", os.environ.get("SIMPLE_CAT_API_TOKEN"))
    if not _loopback(args.host) and not token:
        parser.error("Set JELLYFISH_API_TOKEN before listening on a non-loopback address.")
    if not 1 <= args.port <= 65535:
        parser.error("--port must be 1–65535.")
    try:
        app = create_app(token=token)
    except ValueError as exc:
        parser.error(str(exc))
    import uvicorn

    uvicorn.run(app, host=args.host, port=args.port, access_log=False, proxy_headers=False)


if __name__ == "__main__":
    raise SystemExit(main())
