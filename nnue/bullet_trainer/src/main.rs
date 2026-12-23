/*
 * Bullet GPU trainer for ChessBot NNUE v2:
 *   Architecture : (768 x 4hm -> 768)x2 -> 8 SCReLU
 *                  + Input Factoriser  (l0f -> folded into l0w on save)
 *                  + Output Factoriser (l1s -> folded into l1w/l1b on save)
 *   Inputs       : ChessBucketsMirrored (4 king buckets, mirrored when king file >= 4)
 *   Outputs      : MaterialCount<8>     (bucket = (piece_count - 2) / 4)
 *   Quantisation : QA = 255, QB = 64, SCALE = 400 (int16 AVX2 fast-path guaranteed safe)
 *   Output file  : `checkpoints/chessbot-v2-768-<sb>/quantised.bin` (4,744,720..4,744,768 bytes)
 *                  loaded directly by `bitboards/NNUE.c` (100% compatible with Finny Tables).
 *
 * Target hardware: NVIDIA GeForce GTX 1660 Ti (6 GB VRAM, Turing sm_75).
 *
 * Usage:
 *   cargo run --release -- [train_data] [superbatches] [wdl_proportion] [val_data]
 *
 * Examples:
 *   # Self-play + Lichess mixed dataset (~50M pos) with unseen validation set (recommended):
 *   cargo run --release -- ../data/train_v2.data 24 0.35 ../data/val_v2.data
 *
 *   # Pure self-play dataset with WDL = 0.50:
 *   cargo run --release -- ../data/train_v2.data 24 0.50 ../data/val_v2.data
 */

use std::env;
use bullet_lib::{
    game::{
        inputs::{get_num_buckets, ChessBucketsMirrored},
        outputs::MaterialCount,
    },
    nn::{
        optimiser::{AdamW, AdamWParams},
        InitSettings, Shape,
    },
    trainer::{
        save::SavedFormat,
        schedule::{lr, wdl, TrainingSchedule, TrainingSteps},
        settings::LocalSettings,
    },
    value::{loader::DirectSequentialDataLoader, ValueTrainerBuilder},
};

const HL_SIZE: usize = 768;
const NUM_OUTPUT_BUCKETS: usize = 8;
const QA: i16 = 255;
const QB: i16 = 64;
const SCALE: f32 = 400.0;

/*
 * 4 horizontally-mirrored king buckets (matches NNUE_V2_KING_BUCKET in bitboards/NNUE.h):
 *   0: castled / corner back ranks (a1,b1,g1,h1,a2,b2,g2,h2)
 *   1: central / uncastled back ranks (c1..f1, c2..f2)
 *   2: active king (ranks 3-4)
 *   3: advanced king (ranks 5-8)
 */
#[rustfmt::skip]
const BUCKET_LAYOUT: [usize; 32] = [
    0, 0, 1, 1,
    0, 0, 1, 1,
    2, 2, 2, 2,
    2, 2, 2, 2,
    3, 3, 3, 3,
    3, 3, 3, 3,
    3, 3, 3, 3,
    3, 3, 3, 3,
];

const NUM_INPUT_BUCKETS: usize = get_num_buckets(&BUCKET_LAYOUT);

fn main() {
    let args: Vec<String> = env::args().collect();
    let dataset_path = args
        .get(1)
        .map(String::as_str)
        .unwrap_or("../data/train_v2.data");
    // 1 superbatch = 3,052 * 16,384 ~= 50M positions (avoids accidental 240-epoch overfitting).
    let superbatches: usize = args
        .get(2)
        .and_then(|s| s.parse().ok())
        .unwrap_or(20);
    // 0.35 for ~50/50 self-play + Lichess mix; 0.50 for pure self-play; 0.0 for pure Lichess.
    let wdl_proportion: f32 = args
        .get(3)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0.35);
    let val_path = args.get(4).map(String::as_str);

    let mut trainer = ValueTrainerBuilder::default()
        .dual_perspective()
        .optimiser(AdamW)
        .inputs(ChessBucketsMirrored::new(BUCKET_LAYOUT))
        .output_buckets(MaterialCount::<NUM_OUTPUT_BUCKETS>)
        .save_format(&[
            // Fold the shared 768-input factoriser (l0f) into every king bucket of l0w
            // so C inference has ZERO extra runtime cost.
            SavedFormat::id("l0w")
                .transform(|store, weights| {
                    let factoriser = store.get("l0f").values.f32().repeat(NUM_INPUT_BUCKETS);
                    weights
                        .into_iter()
                        .zip(factoriser)
                        .map(|(a, b)| a + b)
                        .collect()
                })
                .round()
                .quantise::<i16>(QA),
            SavedFormat::id("l0b").round().quantise::<i16>(QA),
            // Fold the shared output factoriser (l1sw) into every output bucket of l1w
            // BEFORE transposing to [NUM_OUTPUT_BUCKETS][2 * HL_SIZE] so sparse endgame
            // buckets (b0, b1) inherit accurate material & positional values from all data!
            SavedFormat::id("l1w")
                .transform(|store, weights| {
                    let shared = store.get("l1sw").values.f32();
                    weights
                        .into_iter()
                        .enumerate()
                        .map(|(idx, w)| w + shared[idx / NUM_OUTPUT_BUCKETS])
                        .collect()
                })
                .round()
                .quantise::<i16>(QB)
                .transpose(),
            SavedFormat::id("l1b")
                .transform(|store, biases| {
                    let sb = store.get("l1sb").values.f32()[0];
                    biases.into_iter().map(|b| b + sb).collect()
                })
                .round()
                .quantise::<i16>(QA * QB),
        ])
        .loss_fn(|output, target| output.sigmoid().squared_error(target))
        .build(|builder, stm_inputs, ntm_inputs, output_buckets| {
            // Shared input factoriser accelerates learning for rare king buckets (ranks 5-8).
            let l0f = builder.new_weights("l0f", Shape::new(HL_SIZE, 768), InitSettings::Zeroed);
            let expanded_factoriser = l0f.repeat(NUM_INPUT_BUCKETS);

            // King-bucketed feature transformer weights
            let mut l0 = builder.new_affine("l0", 768 * NUM_INPUT_BUCKETS, HL_SIZE);
            l0.weights = l0.weights + expanded_factoriser;

            // Shared output head + 8 bucket-specific residual heads (folded on save -> 0 runtime cost).
            let l1_shared = builder.new_affine("l1s", 2 * HL_SIZE, 1);
            let l1_bucket = builder.new_affine("l1", 2 * HL_SIZE, NUM_OUTPUT_BUCKETS);

            let stm_hidden = l0.forward(stm_inputs).screlu();
            let ntm_hidden = l0.forward(ntm_inputs).screlu();
            let hidden_layer = stm_hidden.concat(ntm_hidden);
            l1_shared.forward(hidden_layer) + l1_bucket.forward(hidden_layer).select(output_buckets)
        });

    // Keep |l0w + l0f| <= 1.98 (no int16 overflow) and |l1w + l1sw| <= 1.98 (|outW| <= 127 -> AVX2 fast-path!).
    let stricter_clipping = AdamWParams {
        max_weight: 0.99,
        min_weight: -0.99,
        ..Default::default()
    };
    trainer.optimiser.set_params_for_weight("l0w", stricter_clipping);
    trainer.optimiser.set_params_for_weight("l0f", stricter_clipping);
    trainer.optimiser.set_params_for_weight("l1w", stricter_clipping);
    trainer.optimiser.set_params_for_weight("l1sw", stricter_clipping);

    let schedule = TrainingSchedule {
        net_id: "chessbot-v2-768".to_string(),
        eval_scale: SCALE,
        steps: TrainingSteps {
            batch_size: 16_384,
            batches_per_superbatch: 3052, // ~50M positions per superbatch
            start_superbatch: 1,
            end_superbatch: superbatches,
        },
        wdl_scheduler: wdl::ConstantWDL {
            value: wdl_proportion,
        },
        lr_scheduler: lr::CosineDecayLR {
            initial_lr: 0.001,
            final_lr: 0.00001,
            final_superbatch: superbatches,
        },
        save_rate: 2, // Save frequently so you can pick the exact validation-loss peak
    };

    let settings = LocalSettings {
        threads: 4,
        test_set: val_path.map(|p| bullet_lib::trainer::settings::TestDataset {
            path: p,
            freq: 1,
        }),
        output_directory: "checkpoints",
        batch_queue_size: 32,
    };

    let dataloader = DirectSequentialDataLoader::new(&[dataset_path]);
    trainer.run(&schedule, &settings, &dataloader);
}
