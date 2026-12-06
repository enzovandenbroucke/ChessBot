/*
 * Bullet GPU trainer for ChessBot's (768 -> 512)x2 -> 1 SCReLU NNUE.
 *
 * Target hardware: NVIDIA GeForce GTX 1660 Ti (6 GB VRAM, Turing sm_75).
 * Output format  : `checkpoints/chessbot-512-<sb>/quantised.bin` (789,506 bytes),
 *                  loaded directly by `bitboards/NNUE.c` and `chessbot.exe`.
 *
 * Usage:
 *   cargo run --release -- [dataset_path] [superbatches] [wdl_proportion]
 *
 * Example (25M quiet Lichess positions, eval-only WDL=0.0, 40 superbatches):
 *   cargo run --release -- ../data/lichess_quiet.data 40 0.0
 */

use std::env;
use bullet_lib::{
    game::inputs::Chess768,
    nn::optimiser::AdamW,
    trainer::{
        save::SavedFormat,
        schedule::{lr, wdl, TrainingSchedule, TrainingSteps},
        settings::LocalSettings,
    },
    value::{loader::DirectSequentialDataLoader, ValueTrainerBuilder},
};

const HL_SIZE: usize = 512;
const QA: i16 = 255;
const QB: i16 = 64;
const SCALE: f32 = 400.0;

fn main() {
    let args: Vec<String> = env::args().collect();
    let dataset_path = args
        .get(1)
        .map(String::as_str)
        .unwrap_or("../data/lichess_quiet.data");
    let superbatches: usize = args
        .get(2)
        .and_then(|s| s.parse().ok())
        .unwrap_or(40);
    // 0.0 = pure Stockfish eval supervision (appropriate for lichess_db_eval which has no WDL).
    // Increase to 0.5 when mixing self-play data that includes real game outcomes.
    let wdl_proportion: f32 = args
        .get(3)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0.0);

    let mut trainer = ValueTrainerBuilder::default()
        .dual_perspective()
        .optimiser(AdamW)
        .inputs(Chess768)
        .save_format(&[
            SavedFormat::id("l0w").round().quantise::<i16>(QA),
            SavedFormat::id("l0b").round().quantise::<i16>(QA),
            SavedFormat::id("l1w").round().quantise::<i16>(QB),
            SavedFormat::id("l1b").round().quantise::<i16>(QA * QB),
        ])
        .loss_fn(|output, target| output.sigmoid().squared_error(target))
        .build(|builder, stm_inputs, ntm_inputs| {
            let l0 = builder.new_affine("l0", 768, HL_SIZE);
            let l1 = builder.new_affine("l1", 2 * HL_SIZE, 1);

            let stm_hidden = l0.forward(stm_inputs).screlu();
            let ntm_hidden = l0.forward(ntm_inputs).screlu();
            let hidden_layer = stm_hidden.concat(ntm_hidden);
            l1.forward(hidden_layer)
        });

    let schedule = TrainingSchedule {
        net_id: "chessbot-512".to_string(),
        eval_scale: SCALE,
        steps: TrainingSteps {
            batch_size: 16_384,
            // 6104 * 16,384 = ~100M position views per superbatch.
            // 40 superbatches = ~4B position views (~160 passes over 25M quiet positions).
            batches_per_superbatch: 6104,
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
        save_rate: 10,
    };

    let settings = LocalSettings {
        threads: 4,
        test_set: None,
        output_directory: "checkpoints",
        batch_queue_size: 32,
    };

    let dataloader = DirectSequentialDataLoader::new(&[dataset_path]);
    trainer.run(&schedule, &settings, &dataloader);
}
