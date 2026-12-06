"""Replay PGNs and measure which endgames local Syzygy tables could inform."""

import argparse
from collections import Counter, defaultdict
import contextlib
import gzip
import json
from pathlib import Path
import shutil
import tempfile

import chess
import chess.pgn
import chess.syzygy


LIMITS = (5, 6, 7)
MAX_PIECES = max(LIMITS)
RESULT_POINTS = {'win': 1.0, 'draw': 0.5, 'loss': 0.0}
ADMINISTRATIVE_RESULTS = {'time forfeit', 'adapter failure', 'illegal move'}


def open_text(path):
    if path.suffix.lower() == '.gz':
        return gzip.open(path, 'rt', encoding='utf-8-sig')
    return path.open(encoding='utf-8-sig')


def select_series(records, series):
    pairs = defaultdict(dict)
    for ordinal, record in enumerate(records, 1):
        label, pair_id, leg = record['id'].rsplit(':', 2)
        if label != series:
            continue
        pair = pairs[pair_id]
        if leg in pair or leg not in ('0', '1'):
            raise ValueError(f"Invalid pair member: {record['id']}")
        pair[leg] = ordinal, record

    selected = set()
    excluded = 0
    for pair_id, pair in pairs.items():
        if set(pair) != {'0', '1'}:
            raise ValueError(f'Missing game in pair {series}:{pair_id}')
        first_ordinal, first = pair['0']
        second_ordinal, second = pair['1']
        if (first['white'], first['black'], first['fen'], first['sf_elo']) != (
                second['black'], second['white'], second['fen'], second['sf_elo']):
            raise ValueError(f'Mismatched colors or opening in pair {series}:{pair_id}')
        if '*' in (first['result'], second['result']):
            excluded += 1
        else:
            selected.update((first_ordinal, second_ordinal))

    if not pairs:
        raise ValueError(f'Series not found: {series}')
    return selected, dict(scheduled_games=2 * len(pairs), scheduled_pairs=len(pairs),
                          excluded_incomplete_pairs=excluded)


def verify_headers(headers, record, ordinal):
    if headers is None or (
            headers.get('White'), headers.get('Black'), headers.get('Result'),
            headers.get('Termination'), headers.get('StockfishElo'), headers.board().fen()) != (
            str(record['white']), str(record['black']), record['result'], record['reason'],
            str(record['sf_elo']) if record['sf_elo'] is not None else '-',
            chess.Board(record['fen']).fen()):
        raise ValueError(f"PGN and JSONL differ at game {ordinal} ({record['id']})")


def archive_games(pgn_path, records, selected):
    # Archive PGNs have no game ID. Check the parallel JSONL against every PGN
    # header and parse the moves only for the selected games.
    with open_text(pgn_path) as headers_stream, open_text(pgn_path) as game_stream:
        for ordinal, record in enumerate(records, 1):
            offset = headers_stream.tell()
            verify_headers(chess.pgn.read_headers(headers_stream), record, ordinal)
            if ordinal in selected:
                game_stream.seek(offset)
                game = chess.pgn.read_game(game_stream)
                if game is None or game.errors:
                    raise ValueError(f"Invalid PGN at game {ordinal} ({record['id']})")
                moves = list(game.mainline_moves())
                if len(moves) != record['plies']:
                    raise ValueError(f"PGN and JSONL ply counts differ at {record['id']}")
                yield ordinal, record['id'], game, moves
        if chess.pgn.read_headers(headers_stream) is not None:
            raise ValueError('PGN contains more games than the JSONL')


def ordinary_games(pgn_path):
    with open_text(pgn_path) as stream:
        ordinal = 0
        while (game := chess.pgn.read_game(stream)) is not None:
            ordinal += 1
            if game.errors:
                raise ValueError(f'Invalid PGN at game {ordinal}')
            yield ordinal, game.headers.get('GameId', str(ordinal)), game, list(game.mainline_moves())


def engine_color(headers, engine, opponent):
    white, black = headers['White'], headers['Black']
    if white == engine and black != engine and (opponent is None or black == opponent):
        return chess.WHITE
    if black == engine and white != engine and (opponent is None or white == opponent):
        return chess.BLACK
    return None


def game_result(result, color):
    if result == '1/2-1/2':
        return 'draw'
    if result in ('1-0', '0-1'):
        return 'win' if (result == '1-0') == color else 'loss'
    return 'unfinished'


def probe_position(board, color, tables, accept_draw_claim=False):
    if tables is None:
        return {'status': 'no_tables'}

    outcome = board.outcome(claim_draw=accept_draw_claim)
    if outcome is not None:
        return dict(status='terminal', outcome=game_result(outcome.result(), color))

    side_wdl = tables.get_wdl(board)
    if side_wdl is None:
        return {'status': 'missing_wdl'}
    wdl = side_wdl if board.turn == color else -side_wdl
    probe = dict(status='probed', wdl=wdl)
    if abs(wdl) < 2:
        return dict(probe, outcome='draw')

    if board.halfmove_clock:
        side_dtz = tables.get_dtz(board)
        if side_dtz is None:
            return dict(probe, status='missing_dtz')
        dtz = side_dtz if board.turn == color else -side_dtz
        probe['dtz'] = dtz
        clock_plus_dtz = board.halfmove_clock + abs(dtz)
        if clock_plus_dtz > 100:
            return dict(probe, outcome='draw')
        # DTZ can round down by a ply. Do not infer a result at the boundary.
        if clock_plus_dtz == 100:
            return dict(probe, status='rule50_boundary')

    return dict(probe, outcome='win' if wdl > 0 else 'loss')


def eligibility_entries(game, moves, color, tables, trace):
    board = game.board()
    if type(board) is not chess.Board or board.chess960 or not board.is_valid():
        raise ValueError('The audit requires valid standard-chess positions')
    entries = {}
    previous = None
    accepts_draw = game.headers.get('Termination') in ('FIFTY_MOVES', 'THREEFOLD_REPETITION')
    for ply in range(len(moves) + 1):
        if ply:
            mover = board.turn
            previous_fen = board.fen(en_passant='fen') if trace and previous else None
            board.push(moves[ply - 1])

        count = chess.popcount(board.occupied)
        if count > MAX_PIECES or board.clean_castling_rights():
            previous = None
            continue
        new_limits = [limit for limit in LIMITS if count <= limit and limit not in entries]
        if not new_limits and not trace:
            continue

        evaluation = probe_position(board, color, tables, accepts_draw and ply == len(moves))
        if trace and previous and mover == color and 'outcome' in evaluation and 'outcome' in previous:
            if RESULT_POINTS[evaluation['outcome']] < RESULT_POINTS[previous['outcome']]:
                for entry in entries.values():
                    entry.setdefault('first_engine_drop', dict(ply=ply, move=moves[ply - 1].uci(),
                                                                 fen=previous_fen,
                                                                 start=previous['outcome'],
                                                                 end=evaluation['outcome']))

        for limit in new_limits:
            entries[limit] = dict(ply=ply, remaining_plies=len(moves) - ply, pieces=count,
                                  material=chess.syzygy.calc_key(board),
                                  fen=board.fen(en_passant='fen'), evaluation=evaluation)
        if len(entries) == len(LIMITS) and not trace:
            break
        previous = evaluation

    return entries


def record_entry(summary, entry, result, reason):
    if entry is None:
        return
    summary['reached'] += 1
    summary['actual_results'][result] += 1
    evaluation = entry['evaluation']
    summary['probe_status'][evaluation['status']] += 1
    if entry['remaining_plies']:
        summary['reached_before_final_position'] += 1
    if 'first_engine_drop' in entry:
        summary['games_with_engine_wdl_drop'] += 1
    if evaluation['status'] != 'probed':
        return
    expected = evaluation['outcome']
    summary['wdl_at_entry'][expected] += 1
    if (entry['remaining_plies'] and result in RESULT_POINTS and
            reason.split(':', 1)[0].casefold() not in ADMINISTRATIVE_RESULTS):
        summary['eligible_for_entry_gap'] += 1
        summary['entry_wdl_vs_result'][f'{expected}_then_{result}'] += 1
        summary['entry_points_gap'] += max(0.0, RESULT_POINTS[expected] - RESULT_POINTS[result])


def audit(games, engine, opponent, tables, trace, details, exact_series):
    summaries = {limit: dict(reached=0, reached_before_final_position=0, actual_results=Counter(),
                             probe_status=Counter(), wdl_at_entry=Counter(), eligible_for_entry_gap=0,
                             entry_wdl_vs_result=Counter(), entry_points_gap=0.0,
                             games_with_engine_wdl_drop=0) for limit in LIMITS}
    actual = Counter()
    for ordinal, game_id, game, moves in games:
        color = engine_color(game.headers, engine, opponent)
        if color is None:
            if exact_series:
                raise ValueError(f'Game {game_id} does not match the selected engine/opponent')
            continue
        result = game_result(game.headers['Result'], color)
        reason = game.headers.get('Termination', '')
        actual[result] += 1
        entries = eligibility_entries(game, moves, color, tables, trace)
        for limit, summary in summaries.items():
            record_entry(summary, entries.get(limit), result, reason)
        if details is not None:
            row = dict(game_id=game_id, pgn_game=ordinal, color='white' if color else 'black',
                       opponent=game.headers['Black' if color else 'White'], result=result,
                       termination=reason, plies=len(moves), entries=entries)
            details.write(json.dumps(row) + '\n')

    for summary in summaries.values():
        if not summary['eligible_for_entry_gap']:
            summary['entry_points_gap'] = None
        if not trace:
            summary['games_with_engine_wdl_drop'] = None
    return dict(games=sum(actual.values()), actual_results=actual, limits=summaries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pgn', type=Path, help='PGN file, optionally gzipped')
    parser.add_argument('--engine', required=True, help='Exact PGN player name, e.g. 17')
    parser.add_argument('--opponent', help='Exact PGN opponent name, e.g. Stockfish')
    parser.add_argument('--games-jsonl', type=Path, help='Matching benchmark JSONL, optionally gzipped')
    parser.add_argument('--series', help='Exact benchmark series, e.g. v17:sf-fixed')
    parser.add_argument('--tables', action='append', type=Path, default=[],
                        help='Local directory of .rtbw/.rtbz files (repeatable)')
    parser.add_argument('--trace', action='store_true',
                        help='Find the first WDL drop after a move by the selected engine')
    parser.add_argument('--details', type=Path, help='Create a JSONL file with one row per included game')
    args = parser.parse_args()
    if bool(args.games_jsonl) != bool(args.series):
        parser.error('--games-jsonl and --series must be used together')
    if args.trace and not args.tables:
        parser.error('--trace needs --tables')

    try:
        with contextlib.ExitStack() as stack:
            archive_info = {}
            if args.games_jsonl:
                with open_text(args.games_jsonl) as stream:
                    records = [json.loads(line) for line in stream if line.strip()]
                selected, archive_info = select_series(records, args.series)
                games = archive_games(args.pgn, records, selected)
            else:
                games = ordinary_games(args.pgn)
            stack.callback(games.close)

            tables = None
            table_files = 0
            if args.tables:
                tables = stack.enter_context(chess.syzygy.Tablebase())
                for directory in args.tables:
                    files = tables.add_directory(directory)
                    if files == 0:
                        raise ValueError(f'No .rtbw or .rtbz files found in {directory}')
                    table_files += files

            details = None
            if args.details:
                details = stack.enter_context(tempfile.SpooledTemporaryFile(
                    mode='w+', max_size=1024 * 1024, encoding='utf-8'))
            result = audit(games, args.engine, args.opponent, tables, args.trace, details, bool(args.series))
            if result['games'] == 0:
                raise ValueError('No games matched the selection')
            if details is not None:
                details.seek(0)
                with args.details.open('x', encoding='utf-8') as output:
                    shutil.copyfileobj(details, output)
    except (OSError, EOFError, ValueError, KeyError) as error:
        parser.exit(2, f'Endgame audit: {error}\n')

    print(json.dumps(dict(engine=args.engine, series=args.series, table_files=table_files,
                          trace=args.trace, **archive_info, **result), indent=2))


if __name__ == '__main__':
    main()
