"""Compare two compiled ChessBot adapters with paired games or fixed node budgets."""

import argparse
import contextlib
import datetime
import json
from pathlib import Path
import platform
import random

import chess
import chess.engine

from run import Adapter, ROOT, digest, match, positions
from stats import elo_difference, summarize_pairs


def positive_integer(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return number


def time_control(value):
    try:
        base, increment = map(int, value.split('+'))
        if base > 0 and increment >= 0:
            return base, increment
    except ValueError:
        pass
    raise argparse.ArgumentTypeError('expected BASE_MS+INCREMENT_MS, e.g. 3000+50')


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')


def file_info(path):
    return dict(path=str(path), sha256=digest(path))


def binary_info(path):
    info = file_info(path)
    manifest = path.with_name('build-info.json')
    if manifest.is_file():
        try:
            info['build_info'] = json.loads(manifest.read_text(encoding='utf-8-sig'))
        except ValueError:
            info['build_info'] = file_info(manifest)
    return info


def stockfish_delta(baseline, candidate, seed):
    common = [(a, b) for a, b in zip(baseline, candidate, strict=True)
              if len(a) == len(b) == 2 and None not in a and None not in b]
    if not common:
        return dict(common_pairs=0, score_delta=None, score_delta_ci95=None, elo_delta=None)

    # Encode paired differences in [0, 1] for the existing pair-resampling code.
    differences = [[(1 + b - a) / 2 for a, b in zip(first, second)] for first, second in common]
    summary = summarize_pairs(differences, seed)
    baseline_score = sum(sum(a) for a, _ in common) / (2 * len(common))
    candidate_score = sum(sum(b) for _, b in common) / (2 * len(common))
    baseline_elo, candidate_elo = elo_difference(baseline_score), elo_difference(candidate_score)
    elo_delta = None if None in (baseline_elo, candidate_elo) else candidate_elo - baseline_elo
    return dict(common_pairs=len(common), baseline_score=baseline_score, candidate_score=candidate_score,
                score_delta=2 * summary['score'] - 1,
                score_delta_ci95=[2 * bound - 1 for bound in summary['score_ci95']], elo_delta=elo_delta)


def run_matches(args, fens, out, metadata):
    if args.fixed_ms:
        controls = [dict(match_mode='fixed', base_ms=0, increment_ms=0, move_ms=args.fixed_ms)]
    else:
        controls = [
            dict(match_mode='clock', base_ms=base, increment_ms=increment, move_ms=None)
            for base, increment in (args.time_control or [(3000, 50)])
        ]
    metadata['time_controls'] = controls
    summaries = []
    with contextlib.ExitStack() as stack:
        outputs = {key: stack.enter_context((out / name).open('w', encoding='utf-8'))
                   for key, name in (('games', 'games.jsonl'), ('searches', 'game-searches.jsonl'),
                                     ('pgn', 'games.pgn'))}
        stockfish_workers = []
        if args.stockfish:
            for _ in range(args.jobs):
                worker = stack.enter_context(chess.engine.SimpleEngine.popen_uci(str(args.stockfish), timeout=10))
                if args.sf_elo is not None:
                    option = worker.options['UCI_Elo']
                    if not option.min <= args.sf_elo <= option.max:
                        raise ValueError(f'Stockfish Elo must be in [{option.min}, {option.max}]')
                sf_options = {'Threads': 1, 'Hash': args.sf_hash_mb,
                              'UCI_LimitStrength': args.sf_elo is not None}
                if 'Move Overhead' in worker.options:
                    sf_options['Move Overhead'] = 50
                worker.configure(sf_options)
                stockfish_workers.append(worker)
            metadata['stockfish'] = dict(**file_info(args.stockfish), id=stockfish_workers[0].id, threads=1,
                                         hash_mb=args.sf_hash_mb, uci_elo=args.sf_elo)
        sf = stockfish_workers[0] if stockfish_workers else None
        write_json(out / 'metadata.json', metadata)

        for index, control in enumerate(controls, 1):
            args.match_mode = control['match_mode']
            args.base_ms = control['base_ms']
            args.increment_ms = control['increment_ms']
            args.move_ms = control['move_ms']
            label = f'tc{index}'
            opponents = [] if args.stockfish_only else [('candidate', 'baseline')]
            if sf is not None:
                opponents.extend([('baseline', 'Stockfish'), ('candidate', 'Stockfish')])
            results = []
            summaries.append(dict(time_control=control, matches=results))
            sf_pairs = {}
            for challenger, opponent in opponents:
                reference = sf if opponent == 'Stockfish' else None
                elo = args.sf_elo if reference is not None else None
                matchup = f'{challenger}-vs-{opponent}'
                workers = {'jobs': args.jobs, 'stockfish_workers': stockfish_workers} if args.jobs > 1 else {}
                result = match(challenger, opponent, fens, reference, elo, args, outputs,
                               f'{label}:{matchup}', capture_pairs=reference is not None, **workers)
                if reference is not None:
                    sf_pairs[challenger] = result.pop('pair_scores')
                results.append(dict(challenger=challenger, opponent=opponent, **result))
                write_json(out / 'summary.json', summaries)
                score = result['score']
                outcome = 'no complete pairs' if score is None else f"{score:.1%} over {result['games']} games"
                print(f'{label} {matchup}: {outcome}', flush=True)
            if sf is not None:
                delta = stockfish_delta(sf_pairs['baseline'], sf_pairs['candidate'], args.seed)
                summaries[-1]['stockfish_delta'] = delta
                write_json(out / 'summary.json', summaries)
                if delta['common_pairs']:
                    lo, hi = delta['score_delta_ci95']
                    print(f"{label} candidate delta vs Stockfish: {100 * delta['score_delta']:+.2f} pp "
                          f"(95% {100 * lo:+.2f} to {100 * hi:+.2f}, {delta['common_pairs']} common pairs)",
                          flush=True)


def run_diagnostics(args, fens, out):
    comparisons = []
    with contextlib.ExitStack() as stack:
        clients = {}
        for name, path in args.adapter_paths.items():
            client = Adapter(name, args.binaries, executable=path)
            stack.callback(client.close)
            clients[name] = client
        raw = stack.enter_context((out / 'diagnostics.jsonl').open('w', encoding='utf-8'))
        for budget in args.nodes:
            differences = dict.fromkeys(('move', 'nodes', 'depth', 'score'), 0)
            for fen in fens:
                board = chess.Board(fen)
                replies = {}
                for name, client in clients.items():
                    client.reset()
                    reply = client.search(board, 'nodes', budget)
                    if chess.Move.from_uci(reply['move']) not in board.legal_moves:
                        raise RuntimeError(f'{name}: illegal diagnostic move on {fen}')
                    if not 0 <= reply['nodes'] <= budget:
                        raise RuntimeError(f'{name}: invalid node count on {fen}')
                    replies[name] = reply
                for field in differences:
                    differences[field] += replies['baseline'].get(field) != replies['candidate'].get(field)
                raw.write(json.dumps(dict(fen=fen, budget_nodes=budget, **replies)) + '\n')
                raw.flush()
            comparisons.append(dict(budget_nodes=budget, positions=len(fens),
                                    differences=differences))
            print(f"{budget:,} nodes: {differences['move']}/{len(fens)} positions with different moves", flush=True)
    write_json(out / 'summary.json', comparisons)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument('--baseline-binary', type=Path, required=True)
    common.add_argument('--candidate-binary', type=Path, required=True)
    common.add_argument('--out', type=Path)
    subparsers = parser.add_subparsers(dest='mode', required=True)

    games = subparsers.add_parser('match', parents=[common], help='paired games with the same openings')
    games.add_argument('--openings', type=Path, default=ROOT / 'test_pos_dataset_opening.txt')
    games.add_argument('--pairs', type=positive_integer, default=250)
    games.add_argument('--jobs', type=positive_integer, default=1, help='concurrent opening pairs (default: 1)')
    games.add_argument('--seed', type=int, default=20261002)
    games.add_argument('--max-plies', type=positive_integer, default=512)
    cadence = games.add_mutually_exclusive_group()
    cadence.add_argument('--time-control', type=time_control, action='append',
                         help='BASE_MS+INCREMENT_MS, repeat for several cadences (default: 3000+50)')
    cadence.add_argument('--fixed-ms', type=positive_integer, help='same wall-time budget for every move')
    games.add_argument('--stockfish', type=Path, help='also play each build against this Stockfish')
    games.add_argument('--stockfish-only', action='store_true', help='skip candidate versus baseline games')
    games.add_argument('--sf-elo', type=positive_integer, help='enable Stockfish UCI_LimitStrength at this setting')
    games.add_argument('--sf-hash-mb', type=positive_integer, default=32)

    diagnostics = subparsers.add_parser('diagnostics', parents=[common],
                                        help='compare raw search results for identical node budgets')
    diagnostics.add_argument('--positions', type=Path, default=ROOT / 'benchmarks' / 'positions.txt')
    diagnostics.add_argument('--nodes', type=positive_integer, action='append', required=True,
                             help='node budget, repeat for several budgets')
    args = parser.parse_args(argv)

    args.adapter_paths = dict(baseline=args.baseline_binary.resolve(), candidate=args.candidate_binary.resolve())
    args.binaries = None
    for name, path in args.adapter_paths.items():
        if not path.is_file():
            parser.error(f'{name} binary is not a file: {path}')
    if args.mode == 'match':
        if args.max_plies > 1024:
            parser.error('--max-plies must be at most 1024')
        if (args.fixed_ms and args.fixed_ms > 3600000) or any(
                max(control) > 3600000 for control in (args.time_control or ())):
            parser.error('time settings must be at most 3600000 ms')
        if args.stockfish:
            args.stockfish = args.stockfish.resolve()
            if not args.stockfish.is_file():
                parser.error(f'Stockfish binary is not a file: {args.stockfish}')
        elif args.sf_elo is not None:
            parser.error('--sf-elo requires --stockfish')
        if args.stockfish_only and not args.stockfish:
            parser.error('--stockfish-only requires --stockfish')
        dataset = args.openings.resolve()
        fens = positions(dataset)
        if args.pairs > len(fens):
            parser.error(f'{dataset} contains only {len(fens)} unique starting positions')
        args.jobs = min(args.jobs, args.pairs)
        random.Random(args.seed).shuffle(fens)
        fens = fens[:args.pairs]
    else:
        dataset = args.positions.resolve()
        fens = positions(dataset)
        if any(budget > 2147483647 for budget in args.nodes):
            parser.error('--nodes must be at most 2147483647')

    now = datetime.datetime.now(datetime.timezone.utc)
    out = args.out or ROOT / 'build' / 'ab' / now.strftime('%Y%m%d-%H%M%S-%f')
    out.mkdir(parents=True, exist_ok=False)
    metadata = dict(created_utc=now.isoformat(), status='running', mode=args.mode,
                    platform=platform.platform(), processor=platform.processor(),
                    python=platform.python_version(), chess=chess.__version__, opening_book=False,
                    binaries={name: binary_info(path) for name, path in args.adapter_paths.items()},
                    dataset=file_info(dataset), fens=fens)
    if args.mode == 'match':
        metadata.update(seed=args.seed, pairs=args.pairs, max_plies=args.max_plies,
                        jobs=args.jobs, stockfish_only=args.stockfish_only)
    else:
        metadata['node_budgets'] = args.nodes
    write_json(out / 'metadata.json', metadata)
    try:
        if args.mode == 'match':
            run_matches(args, fens, out, metadata)
        else:
            run_diagnostics(args, fens, out)
    except (Exception, KeyboardInterrupt) as error:
        metadata.update(status='failed', error=str(error))
        write_json(out / 'metadata.json', metadata)
        raise
    metadata.update(status='completed', completed_utc=datetime.datetime.now(datetime.timezone.utc).isoformat())
    write_json(out / 'metadata.json', metadata)
    print(f'Results: {out}')


if __name__ == '__main__':
    main()
