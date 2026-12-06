"""Check archive pairing and Syzygy diagnosis without depending on table files."""

from collections import Counter
import gzip
from pathlib import Path
import sys
import tempfile
import unittest

import chess
import chess.pgn

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'benchmarks'))
import syzygy_audit as audit


ROOK_ENDING = '4k3/8/8/8/8/8/R7/4K3 w - - 0 1'


class Oracle:
    def __init__(self, wdl=None, dtz=None):
        self.wdl = wdl
        self.dtz = dtz

    def get_wdl(self, board):
        return self.wdl(board) if callable(self.wdl) else self.wdl

    def get_dtz(self, board):
        return self.dtz


def game(white, black, fen=ROOK_ENDING, result='1/2-1/2', reason='AGREEMENT', moves=()):
    pgn = chess.pgn.Game()
    pgn.setup(chess.Board(fen))
    pgn.headers.update(White=white, Black=black, Result=result, StockfishElo='2700', Termination=reason)
    pgn.add_line(chess.Move.from_uci(move) for move in moves)
    return pgn


def archive_record(id_, pgn):
    headers = pgn.headers
    return dict(id=id_, white=headers['White'], black=headers['Black'], result=headers['Result'],
                reason=headers['Termination'], sf_elo=2700, fen=pgn.board().fen(),
                plies=len(list(pgn.mainline_moves())))


class ArchiveTests(unittest.TestCase):
    def test_exact_series_and_pgn_identity(self):
        entries = [
            ('v17:sf-fixed:0:0', game('17', 'Stockfish')),
            ('v17:sf-pilot-0:0:0', game('17', 'Stockfish')),
            ('v17:sf-fixed:0:1', game('Stockfish', '17')),
            ('v17:sf-fixed:1:0', game('17', 'Stockfish', result='*')),
            ('v17:sf-fixed:1:1', game('Stockfish', '17')),
        ]
        records = [archive_record(id_, pgn) for id_, pgn in entries]
        selected, counts = audit.select_series(records, 'v17:sf-fixed')
        self.assertEqual(selected, {1, 3})
        self.assertEqual(counts, dict(scheduled_games=4, scheduled_pairs=2, excluded_incomplete_pairs=1))
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'games.pgn.gz'
            with gzip.open(path, 'wt', encoding='utf-8') as output:
                for _, pgn in entries:
                    output.write(str(pgn) + '\n\n')
            games = list(audit.archive_games(path, records, selected))
            self.assertEqual([game_id for _, game_id, _, _ in games], [entries[i][0] for i in (0, 2)])
            records[1]['reason'] = 'unexpected termination'
            with self.assertRaisesRegex(ValueError, 'differ at game 2'):
                list(audit.archive_games(path, records, selected))

    def test_aggregates_and_gap_ignore_administrative_loss(self):
        moves = ('a2a3',)
        pgn = game('17', 'Stockfish', result='0-1', reason='CHECKMATE', moves=moves)
        on_clock = game('Stockfish', '17', result='1-0', reason='time forfeit: 17', moves=moves)
        series = [(1, 'g1', pgn, list(pgn.mainline_moves())), (2, 'g2', on_clock, list(on_clock.mainline_moves()))]
        report = audit.audit(series, '17', 'Stockfish', Oracle(wdl=2), False, None, True)
        self.assertEqual(report['actual_results'], Counter(loss=2))
        self.assertEqual(report['limits'][5]['reached'], 2)
        self.assertEqual(report['limits'][5]['eligible_for_entry_gap'], 1)
        self.assertEqual(report['limits'][5]['entry_wdl_vs_result'], Counter(win_then_loss=1))
        self.assertEqual(report['limits'][5]['entry_points_gap'], 1)


class TablebaseTests(unittest.TestCase):
    def test_wdl_from_engine_perspective_and_rule50(self):
        board = chess.Board(ROOK_ENDING)
        self.assertEqual(audit.probe_position(board, chess.BLACK, Oracle(wdl=2))['outcome'], 'loss')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=1))['outcome'], 'draw')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=-1))['outcome'], 'draw')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle())['status'], 'missing_wdl')
        board.halfmove_clock = 80
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=2))['status'], 'missing_dtz')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=2, dtz=19))['outcome'], 'win')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=2, dtz=20))['status'], 'rule50_boundary')
        self.assertEqual(audit.probe_position(board, chess.WHITE, Oracle(wdl=2, dtz=21))['outcome'], 'draw')

    def test_eligibility_ignores_castling_rights_until_they_are_lost(self):
        pgn = game('17', 'Stockfish', fen='4k3/8/8/8/8/8/8/4K2R w K - 0 1', moves=('h1h2',))
        entries = audit.eligibility_entries(pgn, list(pgn.mainline_moves()), chess.WHITE, None, False)
        self.assertEqual(set(entries), {5, 6, 7})
        for entry in entries.values():
            self.assertEqual(entry['ply'], 1)
            self.assertEqual(entry['remaining_plies'], 0)
            self.assertEqual(entry['evaluation']['status'], 'no_tables')

    def test_trace_reports_only_a_known_engine_drop(self):
        pgn = game('17', 'Stockfish', moves=('a2a3', 'e8d8', 'a3a4'))
        oracle = Oracle(wdl=lambda board: 2 if not board.move_stack else 0)
        entries = audit.eligibility_entries(pgn, list(pgn.mainline_moves()), chess.WHITE, oracle, True)
        self.assertEqual(entries[5]['first_engine_drop'],
                         dict(ply=1, move='a2a3', fen=ROOK_ENDING, start='win', end='draw'))
        unknown = Oracle(wdl=lambda board: 2 if not board.move_stack else None)
        entries = audit.eligibility_entries(pgn, list(pgn.mainline_moves()), chess.WHITE, unknown, True)
        self.assertNotIn('first_engine_drop', entries[5])


if __name__ == '__main__':
    unittest.main()
