"""Tests of the measurement harness, not of chess-engine playing strength."""
import sys
from pathlib import Path
import unittest
import os
import importlib.util
import io
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'benchmarks'))
from stats import elo_difference, performance_summary, summarize_pairs


class StatisticsTests(unittest.TestCase):
    def test_elo_conversion_and_extremes(self):
        self.assertEqual(elo_difference(.5), 0)
        self.assertAlmostEqual(elo_difference(.75), 190.84850188786498)
        self.assertIsNone(elo_difference(0))
        self.assertIsNone(elo_difference(1))

    def test_color_pairs_and_unfinished_exclusion(self):
        result = summarize_pairs([[1.,0.],[.5,.5],[None,1.]], samples=100)
        self.assertEqual((result['wins'],result['draws'],result['losses']), (1,2,1))
        self.assertEqual(result['games'],4)
        self.assertEqual(result['excluded_pairs'],1)
        self.assertEqual(result['score'],.5)
        self.assertLess(result['score_ci95'][0],.5)
        self.assertGreater(result['score_ci95'][1],.5)

    def test_pair_bootstrap_is_seeded(self):
        pairs = [[1.,1.],[1.,.5],[0.,.5],[0.,0.]]
        self.assertEqual(summarize_pairs(pairs),summarize_pairs(pairs))

    def test_extreme_score_keeps_uncertainty(self):
        result = summarize_pairs([[1.,1.]]*100)
        self.assertIsNone(result['elo'])
        self.assertLess(result['score_ci95'][0],1)
        self.assertIsNone(result['elo_ci95'][1])

    def test_no_complete_games(self):
        self.assertIsNone(summarize_pairs([[None,0.]])['score'])

    def test_throughput_weights_actual_elapsed_time(self):
        result = performance_summary([dict(nodes=100,elapsed_ms=100,depth=3),
                                      dict(nodes=900,elapsed_ms=300,depth=5)])
        self.assertEqual(result['nps'],2500)
        self.assertEqual(result['mean_depth'],4)
        self.assertEqual(result['median_depth'],4)

    @unittest.skipUnless(os.name == 'nt', 'Windows delayed launcher')
    def test_delayed_launcher_refuses_incomplete_previous_results(self):
        import tempfile
        import json
        import subprocess
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            old = directory/'old'
            old.mkdir()
            (old/'metadata.json').write_text(json.dumps({'parameters':{'versions':[17],'adjusted':True}}))
            (old/'summary.json').write_text(json.dumps([{'version':17,'fixed':{'games':500}}]))
            state = directory/'state.json'
            command = ['powershell','-NoProfile','-ExecutionPolicy','Bypass','-File',
                       str(Path(__file__).resolve().parents[1]/'benchmarks/after-run.ps1'),
                       '-WaitProcessId','2147483647','-PreviousResults',str(old),
                       '-Book',str(directory/'book.bin'),'-NewResults',str(directory/'new'),
                       '-Binaries',str(directory),'-Python',sys.executable,'-StateFile',str(state)]
            result = subprocess.run(command,capture_output=True,text=True,timeout=15)
            self.assertNotEqual(result.returncode,0)
            saved = json.loads(state.read_text(encoding='utf-8-sig'))
            self.assertEqual(saved['status'],'failed')
            self.assertIn('did not finish v17',saved['detail'])
            self.assertFalse((directory/'new').exists())


@unittest.skipUnless(importlib.util.find_spec('chess'), 'Independent referee package is optional for statistics tests')
class RefereeTests(unittest.TestCase):
    def test_strength_only_run_prioritizes_latest_fixed_results(self):
        import run
        import tempfile
        import json
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            binaries = directory/'binaries'
            binaries.mkdir()
            for version in (16,17):
                (binaries/f'v{version}.exe').write_bytes(b'placeholder')
            (binaries/'build-info.json').write_text('{}')
            book = directory/'book.bin'
            book.write_bytes(bytes(16))
            labels = []
            class Stockfish:
                id = {'name':'test'}
                options = {'UCI_Elo':SimpleNamespace(min=1320,max=3190)}
                def __enter__(self): return self
                def __exit__(self,*args): pass
                def configure(self,options): pass
            def fake_match(version,opponent,fens,sf,elo,args,outputs,label):
                labels.append(label)
                result = summarize_pairs([[.5,.5]],samples=10)
                result.update(reference_elo=elo,calibrated_elo_estimate=elo,book_moves=0)
                return result
            out = directory/'results'
            argv = ['run.py','--mode','strength','--stockfish-only','--adjusted',
                    '--book',str(book),'--binaries',str(binaries),'--out',str(out),
                    '--pairs','1','--pilot-pairs','1','--pilot-rounds','1',
                    '--priority-versions','17','16','--versions','17','16']
            with patch('sys.argv',argv), patch('run.match',side_effect=fake_match), \
                 patch('run.chess.engine.SimpleEngine.popen_uci',return_value=Stockfish()):
                run.main()
            self.assertEqual(labels,['v17:sf-fixed','v16:sf-fixed','v17:sf-pilot-0',
                                     'v17:sf-adjusted','v16:sf-pilot-0','v16:sf-adjusted'])
            self.assertFalse((out/'performance.jsonl').exists())
            text = (out/'summary.md').read_text(encoding='utf-8')
            self.assertNotIn('Nodes/s',text)
            self.assertNotIn('Previous',text)
            metadata = json.loads((out/'metadata.json').read_text())
            self.assertEqual(metadata['status'],'completed')
            self.assertTrue(metadata['opening_book'])
            self.assertEqual(metadata['parameters']['increment_ms'],50)
            self.assertEqual(metadata['parameters']['versions'],[17,16])

    def test_stockfish_receives_equal_decimal_increments_for_both_colors(self):
        import run
        class FakeAdapter:
            def __init__(self, *args, **kwargs): pass
            def reset(self, *args): pass
            def close(self): pass
        args = SimpleNamespace(base_ms=3000,increment_ms=50,max_plies=1,match_mode='clock',binaries=None)
        for color in (run.chess.WHITE, run.chess.BLACK):
            board = run.chess.Board()
            if color == run.chess.BLACK:
                board.push_uci('e2e4')
            limits = []
            class Stockfish:
                def configure(self, options): pass
                def play(self, position, limit, **kwargs):
                    limits.append(limit)
                    return SimpleNamespace(move=next(iter(position.legal_moves)))
            white, black = ('Stockfish',17) if color else (17,'Stockfish')
            with self.subTest(color=color), patch('run.Adapter',FakeAdapter):
                outputs = {k:io.StringIO() for k in ('games','searches','pgn')}
                run.game(white,black,board.fen(),Stockfish(),2700,args,'increment-test',outputs)
                self.assertEqual(limits[0].white_inc, .05)
                self.assertEqual(limits[0].black_inc, .05)
                self.assertEqual(limits[0].white_clock, 3)
                self.assertEqual(limits[0].black_clock, 3)

    def test_adjusted_reference_is_visible_at_extreme_score(self):
        import run
        result = summarize_pairs([[1.,1.]])
        result.update(reference_elo=2850,calibrated_elo_estimate=None)
        self.assertIn('SF 2850',run.fmt_strength(result))
    def test_swapped_colors_are_scored_from_tested_version(self):
        import run
        args = SimpleNamespace(seed=42)
        with patch('run.game', side_effect=[(1.,'CHECKMATE'),(0.,'CHECKMATE')]):
            result = run.match(11,10,['unused fen'],None,None,args,{},'color-test')
        self.assertEqual(result['wins'],2)
        self.assertEqual(result['score'],1)

    def test_unfinished_pair_does_not_inflate_draws(self):
        import run
        with patch('run.game', side_effect=[(.5,'STALEMATE'),(None,'ply limit (unfinished)')]):
            result = run.match(11,10,['unused fen'],None,None,SimpleNamespace(seed=42),{},'unfinished-test')
        self.assertEqual(result['games'],0)
        self.assertEqual(result['excluded_pairs'],1)

    def test_referee_forfeit_and_ply_limit(self):
        import run
        class FakeAdapter:
            response = dict(move='a2a3',elapsed_ms=1,nodes=1,depth=1)
            def __init__(self,*args,**kwargs): pass
            def reset(self,*args): pass
            def close(self): pass
            def search(self,*args): return self.response
        args = SimpleNamespace(base_ms=100,increment_ms=0,max_plies=1,match_mode='clock',binaries=None)
        for response, expected, reason in [
            (dict(move='0000',elapsed_ms=1,nodes=1,depth=1),0.,'illegal move'),
            (dict(move='a2a3',elapsed_ms=101,nodes=1,depth=1),0.,'time forfeit'),
            (dict(move='a2a3',elapsed_ms=1,nodes=1,depth=1),None,'ply limit')]:
            with self.subTest(reason=reason), patch('run.Adapter',FakeAdapter):
                FakeAdapter.response = response
                outputs = {k:io.StringIO() for k in ('games','searches','pgn')}
                score, termination = run.game(11,10,run.chess.STARTING_FEN,None,None,args,'test',outputs)
                self.assertEqual(score,expected)
                self.assertTrue(termination.startswith(reason))
                self.assertIn('Termination',outputs['pgn'].getvalue())


@unittest.skipUnless(importlib.util.find_spec('chess'), 'A/B harness needs the independent referee')
class ABTests(unittest.TestCase):
    def test_parallel_pairs_keep_stockfish_processes_separate_and_match_by_index(self):
        from collections import Counter
        from io import StringIO
        import json
        from threading import Barrier
        from run import match

        references = (object(), object())
        overlap = Barrier(2, timeout=3)

        def fake_game(white, black, fen, ref, elo, args, game_id, outputs):
            index, swapped = map(int, game_id.rsplit(':', 2)[1:])
            if not swapped:
                overlap.wait()
            for key in ('games', 'pgn', 'searches'):
                outputs[key].write(json.dumps({'id': game_id, 'worker': references.index(ref)}) + '\n')
            return float(index == swapped), 'completed'

        outputs = {key: StringIO() for key in ('games', 'pgn', 'searches')}
        with patch('run.game', side_effect=fake_game):
            result = match('candidate', 'Stockfish', ['a', 'b'], references[0], 2770,
                           SimpleNamespace(seed=17), outputs, 'parallel', capture_pairs=True,
                           jobs=2, stockfish_workers=references)
        self.assertEqual(result['pair_scores'], [[1, 1], [0, 0]])
        self.assertEqual(result['games'], 4)
        rows = [json.loads(line) for line in outputs['games'].getvalue().splitlines()]
        self.assertEqual(Counter(row['worker'] for row in rows), {0: 2, 1: 2})
        self.assertEqual(rows[0]['id'].rsplit(':', 1)[0], rows[1]['id'].rsplit(':', 1)[0])

    def test_stockfish_delta_uses_only_common_complete_pairs(self):
        from ab import stockfish_delta

        baseline = [[0, .5], [.5, 1], [None, 0]]
        candidate = [[.5, .5], [1, .5], [1, 1]]
        result = stockfish_delta(baseline, candidate, 17)
        self.assertEqual(result['common_pairs'], 2)
        self.assertEqual(result['score_delta'], .125)
        self.assertGreater(result['elo_delta'], 0)
        self.assertIsNone(stockfish_delta(baseline[2:], candidate[2:], 17)['score_delta'])

    def test_cadences_and_stockfish_use_the_same_openings(self):
        import ab
        import json
        import tempfile

        class Stockfish:
            id = {'name': 'test'}
            options = {'UCI_Elo': SimpleNamespace(min=1320, max=3190)}
            def __enter__(self): return self
            def __exit__(self, *args): pass
            def configure(self, options): self.configuration = options

        calls = []
        def fake_match(challenger, opponent, fens, sf, elo, args, outputs, label, *, capture_pairs=False):
            calls.append((challenger, opponent, tuple(fens), args.base_ms, args.increment_ms, elo))
            result = summarize_pairs([[.5, .5]])
            result.update(reference_elo=elo, calibrated_elo_estimate=elo)
            if capture_pairs:
                result['pair_scores'] = [[.5, .5], [.5, .5]]
            return result

        sf = Stockfish()
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            baseline = directory / 'known-good.exe'
            candidate = directory / 'patch.exe'
            opponent = directory / 'stockfish.exe'
            out = directory / 'results'
            for binary in (baseline, candidate, opponent):
                binary.write_bytes(binary.name.encode())
            with patch('ab.match', side_effect=fake_match), \
                 patch('ab.chess.engine.SimpleEngine.popen_uci', return_value=sf):
                ab.main(['match', '--baseline-binary', str(baseline), '--candidate-binary', str(candidate),
                         '--stockfish', str(opponent), '--sf-elo', '2770', '--out', str(out), '--pairs', '2',
                         '--time-control', '3000+50', '--time-control', '30000+300'])
            metadata = json.loads((out / 'metadata.json').read_text(encoding='utf-8'))
            summary = json.loads((out / 'summary.json').read_text(encoding='utf-8'))
            self.assertEqual(metadata['status'], 'completed')
            self.assertEqual(Path(metadata['binaries']['baseline']['path']), baseline)
            self.assertNotEqual(metadata['binaries']['baseline']['sha256'], metadata['binaries']['candidate']['sha256'])
            self.assertEqual([len(cadence['matches']) for cadence in summary], [3, 3])
            self.assertEqual([cadence['stockfish_delta']['score_delta'] for cadence in summary], [0, 0])

        self.assertEqual(sf.configuration, dict(Threads=1, Hash=32, UCI_LimitStrength=True))
        self.assertEqual(len({call[2] for call in calls}), 1)
        self.assertEqual([call[:2] for call in calls], [
            ('candidate', 'baseline'), ('baseline', 'Stockfish'), ('candidate', 'Stockfish')
        ] * 2)
        self.assertEqual([call[3:] for call in calls],
                         [(3000, 50, None), (3000, 50, 2770), (3000, 50, 2770),
                          (30000, 300, None), (30000, 300, 2770), (30000, 300, 2770)])

    def test_diagnostics_reset_each_position_and_record_both_replies(self):
        import ab
        import chess
        import json
        import tempfile

        class FakeAdapter:
            def __init__(self, name, binaries, *, executable):
                self.name = name
                calls.append(executable)
            def reset(self): calls.append('reset')
            def close(self): pass
            def search(self, board, mode, budget):
                calls.append((mode, budget))
                return dict(move='e2e4' if self.name == 'baseline' else 'd2d4',
                            nodes=budget, depth=4, elapsed_ms=10)

        calls = []
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            out = directory / 'results'
            binary = directory / 'chessbot.exe'
            binary.write_bytes(b'placeholder')
            dataset = directory / 'positions.txt'
            dataset.write_text(chess.STARTING_FEN + '\n', encoding='utf-8')
            with patch('ab.Adapter', FakeAdapter):
                ab.main(['diagnostics', '--baseline-binary', str(binary), '--candidate-binary', str(binary),
                         '--out', str(out), '--positions', str(dataset), '--nodes', '1000', '--nodes', '2000'])
            records = [json.loads(line) for line in (out / 'diagnostics.jsonl').read_text().splitlines()]
            self.assertEqual([record['budget_nodes'] for record in records], [1000, 2000])
            self.assertEqual(records[0]['candidate']['move'], 'd2d4')
            self.assertEqual(records[0]['baseline']['move'], 'e2e4')
            summary = json.loads((out / 'summary.json').read_text(encoding='utf-8'))
            self.assertEqual(summary[0]['differences'], dict(move=1, nodes=0, depth=0, score=0))
        self.assertEqual(calls[:2], [binary, binary])
        self.assertEqual(calls[2:], ['reset', ('nodes', 1000), 'reset', ('nodes', 1000),
                                    'reset', ('nodes', 2000), 'reset', ('nodes', 2000)])


@unittest.skipUnless(os.environ.get('CHESSBOT_BENCH_INTEGRATION'), 'Enable native adapter integration explicitly')
class AdapterIntegrationTests(unittest.TestCase):
    def test_each_version_telemetry_and_replayed_history(self):
        import chess
        from run import Adapter, ROOT
        for version in range(10,18):
            with self.subTest(version=version):
                client = Adapter(version, Path(os.environ.get('CHESSBOT_BENCH_BINARIES', ROOT/'build/benchmarks')))
                try:
                    client.reset()
                    board = chess.Board()
                    for text in ('e2e4','e7e5','g1f3'):
                        board.push_uci(text)
                    result = client.search(board,'fixed',100)
                    self.assertIn(chess.Move.from_uci(result['move']),board.legal_moves)
                    self.assertGreater(result['nodes'],0)
                    self.assertGreater(result['depth'],0)
                    self.assertGreater(result['elapsed_ms'],0)
                    self.assertGreater(result['elapsed_ms'],50)
                    client.reset()
                    terminal = chess.Board('7k/6Q1/5K2/8/8/8/8/8 b - - 0 1')
                    result = client.search(terminal,'fixed',100)
                    self.assertEqual(result['move'],'0000')
                    self.assertEqual(result['depth'],0)
                    self.assertEqual(result['nodes'],0)
                finally:
                    client.close()

    def test_v18_fixed_node_search_is_repeatable(self):
        import chess
        from run import Adapter, ROOT
        binaries = Path(os.environ.get('CHESSBOT_BENCH_BINARIES', ROOT/'build/benchmarks'))
        client = Adapter('candidate', None, executable=binaries/'v18.exe')
        try:
            board = chess.Board()
            replies = []
            for _ in range(2):
                client.reset()
                replies.append(client.search(board, 'nodes', 20000))
            first, second = replies
            self.assertIn(chess.Move.from_uci(first['move']), board.legal_moves)
            self.assertGreater(first['depth'], 0)
            self.assertEqual(first['nodes'], 20000)
            self.assertIsInstance(first['score'], int)
            for field in ('move', 'nodes', 'depth', 'score'):
                self.assertEqual(first[field], second[field])
        finally:
            client.close()

    def test_book_loading_use_exit_reset_and_fixed_search(self):
        import chess
        import chess.polyglot
        import struct
        import tempfile
        from run import Adapter, ROOT
        binaries = Path(os.environ.get('CHESSBOT_BENCH_BINARIES', ROOT/'build/benchmarks'))
        with tempfile.TemporaryDirectory() as directory:
            book = Path(directory)/'test.bin'
            board = chess.Board()
            book.write_bytes(struct.pack('>QHHI', chess.polyglot.zobrist_hash(board), (12 << 6) | 28, 1, 0))
            for version in (10,11,12,13,14,15,16,18):
                with self.subTest(version=version):
                    client = Adapter(version, binaries, book)
                    try:
                        client.reset(42)
                        first = client.search(board, 'clock', 1000, 50)
                        self.assertEqual(first['move'], 'e2e4')
                        self.assertTrue(first['book'])
                        self.assertEqual(first['nodes'], 0)
                        outside = board.copy()
                        outside.push_uci('e2e4')
                        self.assertFalse(client.search(outside, 'clock', 1000, 50)['book'])
                        self.assertFalse(client.search(board, 'clock', 1000, 50)['book'])
                        client.reset(42)
                        self.assertTrue(client.search(board, 'clock', 1000, 50)['book'])
                        fixed = client.search(board, 'fixed', 30)
                        self.assertFalse(fixed['book'])
                        self.assertGreater(fixed['nodes'], 0)
                    finally:
                        client.close()
            with self.assertRaises(RuntimeError):
                Adapter(18, binaries, Path(directory)/'missing.bin')


if __name__ == '__main__':
    unittest.main()
