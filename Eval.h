#ifndef EVAL_H
#define EVAL_H

#include "Piece.h"
#include "Move.h"
#include "Data.h"
#include "Types.h"

/* Historical baselines retained for experiments with older search versions. */
int tapered_eval(Position* pos); /* Full material/PST recomputation, side to move. */
int ancientEvalCompute(Position *pos); /* Material only, White's perspective. */
void recomputeEvaluation(Position* pos);

void applyMoveEvaluation(Position *pos,uint64_t m);
void undoMoveEvaluation(Position *pos,uint64_t m);

/* Experimental term: currently not included by eval() or evalNew(). */
void evaluateMobility(Position* pos, int* mgScore, int* egScore);
int staticEval(Position* pos);
int evalQS(Position* pos); /* Historical blend with cached pawn terms only. */
int eval(Position* pos); /* Pawn structure and bishop pair, used by v14/v16. */
int evalNewHCE(Position* pos); /* Handcrafted eval (pawn structure, rooks, king safety). */
int evalNew(Position* pos); /* Active eval: NNUE when loaded & enabled, otherwise HCE. */
int evalNewWhite(Position* pos); /* UI score from White's perspective. */

#ifdef CHESSBOT_EVAL_TUNER
void printEvalTuningParameters(FILE* output);
void printEvalTuningFeatures(Position* pos, FILE* output);
#endif

#endif
