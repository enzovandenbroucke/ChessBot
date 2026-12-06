"""Fit v17's existing evaluation weights from quiet positions in PGN games."""

import argparse
from dataclasses import dataclass
import gzip
import hashlib
import json
import math
from pathlib import Path
import random
import re

import chess.pgn

from run import Adapter


RESULTS = {'1-0': 1.0, '1/2-1/2': 0.5, '0-1': 0.0}


class SelectedGames(chess.pgn.GameBuilder):
    def __init__(self, engine, opponent):
        super().__init__()
        self.engine = engine
        self.opponent = opponent

    def end_headers(self):
        sides = {self.game.headers.get('White'), self.game.headers.get('Black')}
        if ((self.engine and self.engine not in sides) or
                (self.opponent and self.opponent not in sides) or
                self.game.headers.get('Result') not in RESULTS):
            return chess.pgn.SKIP


@dataclass(frozen=True)
class Sample:
    position: str
    opening: str
    result: float
    fixed: int
    terms: tuple


def position_key(board):
    return ' '.join(board.fen().split()[:4])


def groups(path, engine, opponent):
    read = gzip.open if path.suffix == '.gz' else open
    with read(path, 'rt', encoding='utf-8-sig') as stream:
        while (game := chess.pgn.read_game(stream, Visitor=lambda: SelectedGames(engine, opponent))) is not None:
            sides = {game.headers.get('White'), game.headers.get('Black')}
            if game.errors or (engine and engine not in sides) or (opponent and opponent not in sides):
                continue
            result = RESULTS.get(game.headers.get('Result'))
            board = game.board()
            if result is not None and type(board) is chess.Board and not board.chess960 and board.is_valid():
                yield board, list(game.mainline_moves()), result


def collect(adapter, args, defaults):
    accepted = []
    games = 0
    for path in args.pgn:
        for board, moves, result in groups(path, args.engine, args.opponent):
            if args.max_games and games >= args.max_games:
                return accepted, games
            games += 1
            opening = position_key(board) if board.fen() != chess.STARTING_FEN else None
            for ply, played in enumerate(moves):
                if opening is None and ply == args.opening_plies:
                    opening = position_key(board)
                if (opening is not None and ply >= args.skip_plies and
                        (ply - args.skip_plies) % args.stride == 0 and not board.is_check()):
                    fen = board.fen()
                    if not adapter.command('position ' + fen).get('ok'):
                        raise RuntimeError(f'Collector rejected {fen}')
                    row = adapter.command('eval-features')
                    if row['quiet']:
                        terms = tuple(row['features'])
                        score = row['fixed'] + sum(a * b for a, b in zip(terms, defaults))
                        if len(terms) != len(defaults) or math.trunc(score / 24) != row['score_white']:
                            raise RuntimeError('Evaluation trace does not match v17')
                        accepted.append(Sample(position_key(board), opening, result, row['fixed'], terms))
                board.push(played)
    return accepted, games


def split(samples, seed, fraction):
    openings = sorted({row.opening for row in samples})
    if len(openings) < 2:
        raise ValueError('Need quiet samples from at least two distinct opening groups')
    random.Random(seed).shuffle(openings)
    count = max(1, min(len(openings) - 1, round(len(openings) * fraction)))
    heldout = set(openings[:count])
    validation = [row for row in samples if row.opening in heldout]
    heldout_positions = {row.position for row in validation}
    training = [row for row in samples if row.opening not in heldout and row.position not in heldout_positions]
    if not training or not validation:
        raise ValueError('Opening split produced an empty training or validation set')
    return training, validation


def predictions(samples, weights):
    return [row.fixed + sum(term * weight for term, weight in zip(row.terms, weights)) for row in samples]


def loss(numerators, labels, scale):
    error = 0.0
    for numerator, target in zip(numerators, labels):
        x = scale * math.trunc(numerator / 24)
        expected = 1.0 / (1.0 + math.exp(-max(-40.0, min(40.0, x))))
        error += (expected - target) ** 2
    return error / len(labels)


def fit(training, defaults, sweeps, penalty):
    weights = list(defaults)
    current = predictions(training, weights)
    labels = [row.result for row in training]
    scales = [0.001 * 1.2**i for i in range(19)]
    scale = min(scales, key=lambda value: loss(current, labels, value))
    columns = list(zip(*(row.terms for row in training)))
    regularization = 0.0
    best = loss(current, labels, scale)
    for step in (8, 4, 2, 1):
        for _ in range(sweeps):
            moved = False
            for i, column in enumerate(columns):
                prior = defaults[i]
                old_weight = weights[i]
                if not any(column):
                    continue
                old_penalty = ((old_weight - prior) / prior) ** 2
                winner = None
                for delta in (-step, step):
                    value = old_weight + delta
                    if not 0 <= value <= 2 * prior:
                        continue
                    candidate = [score + delta * feature for score, feature in zip(current, column)]
                    extra = ((value - prior) / prior) ** 2 - old_penalty
                    objective = loss(candidate, labels, scale) + penalty * (regularization + extra)
                    if objective < best - 1e-12:
                        best = objective
                        winner = (value, candidate, extra)
                if winner is not None:
                    weights[i], current, extra = winner
                    regularization += extra
                    moved = True
            if not moved:
                break
    return weights, scale


def write_header(path, names, weights):
    if not all(re.fullmatch(r'(MG|EG)_[A-Z0-9_]+', name) for name in names):
        raise ValueError('Collector returned an invalid evaluation parameter name')
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = ['/* Generated by benchmarks/tune_eval.py. */', '#define CHESSBOT_EVAL_SELECTED_VALUES \\']
    lines.extend(f'    [PARAM_{name}] = {value},' + (' \\' if i < len(names) - 1 else '')
                 for i, (name, value) in enumerate(zip(names, weights)))
    path.write_text('\n'.join(lines) + '\n', encoding='ascii')


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('pgn', nargs='+', type=Path)
    cli.add_argument('--collector', required=True, type=Path)
    cli.add_argument('--out-header', required=True, type=Path)
    cli.add_argument('--engine', help='Exact PGN player name to include, for example 17')
    cli.add_argument('--opponent', help='Exact PGN opponent name to include')
    cli.add_argument('--max-games', type=int, default=0, help='Read all matching games when zero')
    cli.add_argument('--opening-plies', type=int, default=8, help='Opening grouping ply for standard-start games')
    cli.add_argument('--skip-plies', type=int, default=12, help='Plies to skip from the PGN starting FEN')
    cli.add_argument('--stride', type=int, default=7)
    cli.add_argument('--seed', type=int, default=17)
    cli.add_argument('--validation', type=float, default=0.2)
    cli.add_argument('--sweeps', type=int, default=3, help='Maximum passes over the weights at each step size')
    cli.add_argument('--penalty', type=float, default=0.0001, help='Penalty for moving away from baseline weights')
    args = cli.parse_args()
    if (min(args.max_games, args.opening_plies, args.skip_plies) < 0 or
            min(args.stride, args.sweeps) < 1 or not 0 < args.validation < 1 or
            not math.isfinite(args.penalty) or args.penalty < 0):
        cli.error('Invalid sample, split or fitting options')
    output = args.out_header.resolve()
    report_path = output.with_suffix('.json')
    if output.suffix.lower() != '.h' or any(path.resolve() in (output, report_path) for path in args.pgn):
        cli.error('Choose a .h output path distinct from the PGN inputs')
    adapter = Adapter('collector', None, executable=args.collector.resolve())
    try:
        parameters = adapter.command('eval-parameters')['weights']
        names = [parameter['name'] for parameter in parameters]
        defaults = [parameter['value'] for parameter in parameters]
        if not names or len(names) != len(set(names)) or min(defaults) <= 0:
            raise RuntimeError('Invalid default evaluation weights')
        samples, games = collect(adapter, args, defaults)
    finally:
        adapter.close()
    try:
        training, validation = split(samples, args.seed, args.validation)
    except ValueError as error:
        cli.error(str(error))
    weights, scale = fit(training, defaults, args.sweeps, args.penalty)
    report = {
        'games': games,
        'seed': args.seed,
        'filters': {'engine': args.engine, 'opponent': args.opponent, 'stride': args.stride,
                    'skip_plies': args.skip_plies, 'opening_plies': args.opening_plies},
        'fit': {'scale': scale, 'penalty': args.penalty, 'sweeps': args.sweeps},
        'pgn': [str(path.resolve()) for path in args.pgn],
        'collector_sha256': hashlib.sha256(args.collector.read_bytes()).hexdigest(),
        'baseline_weights': dict(zip(names, defaults)),
        'candidate_weights': dict(zip(names, weights)),
    }
    for name, rows in (('training', training), ('holdout', validation)):
        labels = [row.result for row in rows]
        report[name] = {
            'positions': len(rows),
            'opening_groups': len({row.opening for row in rows}),
            'baseline_brier': loss(predictions(rows, defaults), labels, scale),
            'candidate_brier': loss(predictions(rows, weights), labels, scale),
        }
    write_header(output, names, weights)
    report_path.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps({key: report[key] for key in ('games', 'training', 'holdout')}, indent=2))
    print(f'Weights: {output}\nReport: {report_path}')


if __name__ == '__main__':
    main()
