# SPDX-License-Identifier: GPL-3.0-or-later
import unittest
from unittest.mock import patch

import chess
from starlette.testclient import TestClient

from chess_engine.api import create_app


class ApiTests(unittest.TestCase):
    def setUp(self):
        self.client = self.enterContext(TestClient(create_app(), base_url="http://127.0.0.1",
                                                   client=("127.0.0.1", 49100)))

    def test_plan_is_stateless_and_uses_the_same_legal_candidates_as_the_bot(self):
        payload = {"fen": "7k/8/8/4P3/8/8/8/K7 w - - 0 25", "request_id": "game-8"}
        with patch("chess_engine.api.create_engine", side_effect=AssertionError("Plan called search")):
            response = self.client.post("/v1/plan", json=payload)
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertEqual(data["request_id"], "game-8")
        self.assertEqual(data["plan"]["goal"], "advance_passed_pawn")
        self.assertIn({"uci": "e5e6", "san": "e6"}, data["plan"]["candidates"])
        self.assertNotIn("search", data)
        self.assertEqual(self.client.post("/v1/plan", json={}).json()["position"]["fen"], chess.STARTING_FEN)

    def test_analyze_returns_a_replayable_variation_from_mixed_san_and_uci(self):
        response = self.client.post("/v1/analyze", json={"moves": ["e4", "e7e5"], "time_ms": 100, "max_depth": 3})
        self.assertEqual(response.status_code, 200)
        data = response.json()
        search = data["search"]
        self.assertGreaterEqual(search["depth"], 1)
        self.assertEqual(search["variation"][0], search["best_move"])
        board = chess.Board(data["position"]["fen"])
        for item in search["variation"]:
            move = board.parse_uci(item["uci"])
            self.assertEqual(board.san(move), item["san"])
            board.push(move)

    def test_terminal_positions_and_repetition_have_no_suggested_move(self):
        mate = self.client.post("/v1/analyze", json={"fen": "7k/6Q1/6K1/8/8/8/8/8 b - - 0 1"}).json()
        self.assertIsNone(mate["search"])
        self.assertIsNone(mate["plan"])
        self.assertEqual(mate["static_evaluation"], {"type": "mate", "plies": 0, "winner": "white"})
        repetition = self.client.post("/v1/plan", json={"moves": ["Nf3", "Nf6", "Ng1", "Ng8"] * 2}).json()
        self.assertEqual(repetition["position"]["termination"], "threefold_repetition")
        self.assertIsNone(repetition["plan"])

    def test_invalid_moves_and_limits_are_rejected(self):
        for data in ({"moves": ["e2e5"], "request_id": "bad-move"}, {"time_ms": True},
                     {"fen": "8/8/8/8/8/8/8/8 w - - 0 1"}):
            with self.subTest(data=data):
                response = self.client.post("/v1/analyze", json=data)
                self.assertEqual(response.status_code, 400)
                self.assertEqual(response.json()["error"]["code"], "invalid_request")
                if "request_id" in data:
                    self.assertEqual(response.json()["request_id"], data["request_id"])
        self.assertEqual(self.client.post("/v1/analyze", content="{} ").status_code, 415)
        headers = {"Content-Type": "application/json"}
        self.assertEqual(self.client.post("/v1/analyze", content="{", headers=headers).status_code, 400)
        self.assertEqual(self.client.post("/v1/plan", content=" " * 33000, headers=headers).status_code, 413)

    def test_remote_access_requires_the_bearer_token(self):
        self.assertEqual(self.client.get("/v1/health", headers={"Host": "external.example"}).status_code, 403)
        token = "temporary-engine-test-token"
        with TestClient(create_app(token=token), base_url="http://external.example") as client:
            no_token = client.get("/v1/health")
            self.assertEqual(no_token.status_code, 401)
            self.assertEqual(no_token.headers["WWW-Authenticate"], "Bearer")
            authenticated = client.post("/v1/plan", headers={"Authorization": f"Bearer {token}"}, json={})
            self.assertEqual(authenticated.status_code, 200)
