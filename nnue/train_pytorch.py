"""Script PyTorch pedagogique et corrige pour entrainer le meme NNUE que Bullet.

NOTE : Pour l'entrainement reel en production sur GTX 1660 Ti, privilegiez le trainer
Bullet dans `bitboards/nnue/bullet_trainer/` (10x-30x plus rapide sur GPU).
Ce script implemente EXACTEMENT la meme architecture, la meme loss et le meme format
binaire `quantised.bin` (789 506 octets) charge par `bitboards/NNUE.c`, afin de
comprendre clairement chaque correction apportee a votre precedent script PyTorch.

=== Resume des 4 corrections par rapport a votre ancien `train_nnue.py` ===
1. Suppression du plafond artificiel a +/-254 cp :
   - Avant : `out = l2(clamp(l1(x), 0, 1))` retournait directement des centipions,
     tout en clampant `l2.weight` dans `[-127/16, +127/16] = [-7.94, +7.94]`.
     Avec 32 neurones dans `[0, 1]`, le reseau ne pouvait jamais depasser ~254 cp !
   - Maintenant : le reseau predit un score normalise multiplie par `SCALE = 400.0`
     (`pred_cp = self.out(hidden) * SCALE`). Les poids restent dans `[-1.98, +1.98]`
     tandis que la sortie couvre sans effort `[-3000, +3000]` cp.
2. Architecture moderne `(768 -> 512)x2 -> 1` avec SCReLU :
   - Avant : `768 -> 256 -> 32 -> 1` avec CReLU (`l1` coute 16 384 MACs par eval).
   - Maintenant : plus de couches `l1`/`l2` — uniquement `clamp(acc, 0, 1)^2` suivi
     d'un produit scalaire vectorise AVX2 de taille 1024 (`_mm256_madd_epi16`).
3. Quantification coherente sans ecrasement du Feature Transformer :
   - Avant : `ft_clipper(0.094)` + `QA=127` reduisait chaque poids FT a `[-12..+12]`
     (~4,5 bits sur 16 !), et `QB=16` a l'export contredisait `QB=64` en C/validation.
   - Maintenant : `QA = 255`, `QB = 64`, `SCALE = 400`, clip uniforme a `[-1.98, +1.98]`
     (identique a Bullet `AdamW`). Ainsi `max(|out_w_q|) = 127` et `255 * 127 = 32385`
     tient exactement dans `int16` sans debordement en AVX2.
4. Lecture directe du dataset Bullet `.data` filtre (positions *quiet* uniquement)
   et mesure de saturation corrigee (incluant `+ self.ft_bias`).
"""
from __future__ import annotations

import argparse
import os
import struct
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
from torch.utils.data import DataLoader, Dataset

# ==============================================================================
# 1. CONSTANTES IDENTIQUES A BULLET ET A `bitboards/NNUE.h`
# ==============================================================================
INPUTS = 768
HIDDEN = 512
QA = 255
QB = 64
SCALE = 400.0
WEIGHT_CLIP = 1.98  # round(1.98 * 64) = 127 -> 255 * 127 = 32385 <= 32767 (int16 safe)

RECORD_DTYPE = np.dtype([
    ("occ", "<u8"),
    ("pcs", "u1", 16),
    ("score", "<i2"),
    ("result", "u1"),
    ("ksq", "u1"),
    ("opp_ksq", "u1"),
    ("extra", "u1", 3),
])
assert RECORD_DTYPE.itemsize == 32


# ==============================================================================
# 2. DECODAGE DIRECT DES ENREGISTREMENTS BULLET 32 OCTETS
# ==============================================================================
def decode_bullet_batch(records: np.ndarray) -> tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Decode un batch de structs `ChessBoard` Bullet (32 octets) en features Chess768.

    Chaque enregistrement Bullet est deja stocke du point de vue du camp au trait (STM) :
      - `stm_feats` : perspective du camp au trait (`rel_color * 384 + pt * 64 + sq`)
      - `ntm_feats` : perspective de l'adversaire  (`(rel_color ^ 1) * 384 + pt * 64 + (sq ^ 56)`)
    """
    batch_size = len(records)
    stm_indices: list[int] = []
    ntm_indices: list[int] = []
    offsets: list[int] = []

    occs = records["occ"]
    pcs_arr = records["pcs"]

    for b in range(batch_size):
        offsets.append(len(stm_indices))
        occ = int(occs[b])
        pcs = pcs_arr[b]
        idx = 0
        while occ:
            lsb = occ & -occ
            sq = lsb.bit_length() - 1
            occ ^= lsb

            byte_val = int(pcs[idx >> 1])
            nibble = (byte_val >> 4) if (idx & 1) else (byte_val & 0x0F)
            rel_color = (nibble >> 3) & 1
            pt = nibble & 0x07

            stm_indices.append(rel_color * 384 + pt * 64 + sq)
            ntm_indices.append((rel_color ^ 1) * 384 + pt * 64 + (sq ^ 56))
            idx += 1

    scores = torch.from_numpy(records["score"].astype(np.float32))
    results = torch.from_numpy(records["result"].astype(np.float32) * 0.5)  # 0->0.0, 1->0.5, 2->1.0
    return (
        torch.tensor(stm_indices, dtype=torch.long),
        torch.tensor(ntm_indices, dtype=torch.long),
        torch.tensor(offsets, dtype=torch.long),
        scores,
        results,
    )


class BulletDataset(Dataset):
    """Dataset memmap lisant directement `lichess_quiet.data` sans surcharge RAM."""

    def __init__(self, data_path: str | Path, start: int = 0, count: int | None = None):
        all_records = np.memmap(data_path, dtype=RECORD_DTYPE, mode="r")
        end = len(all_records) if count is None else min(len(all_records), start + count)
        self.records = all_records[start:end]

    def __len__(self) -> int:
        return len(self.records)

    def __getitem__(self, idx: int):
        return self.records[idx]


def collate_bullet(batch: list[np.void]):
    arr = np.asarray(batch, dtype=RECORD_DTYPE)
    return decode_bullet_batch(arr)


# ==============================================================================
# 3. ARCHITECTURE `(768 -> 512)x2 -> 1` SCReLU
# ==============================================================================
class ChessBotNNUE(nn.Module):
    def __init__(self, hidden: int = HIDDEN):
        super().__init__()
        # EmbeddingBag(..., mode="sum") additionne directement les colonnes actives sur GPU,
        # sans tenseur padde a 32 pieces ni couche intermediaire inutile.
        self.ft = nn.EmbeddingBag(INPUTS, hidden, mode="sum", sparse=False)
        self.ft_bias = nn.Parameter(torch.zeros(hidden))
        self.out = nn.Linear(2 * hidden, 1)

        # Initialisation Kaiming/uniforme raisonnable pour eviter la saturation initiale.
        nn.init.uniform_(self.ft.weight, -0.05, 0.05)
        nn.init.uniform_(self.out.weight, -0.05, 0.05)
        nn.init.zeros_(self.out.bias)

    def forward(
        self,
        stm_idx: torch.Tensor,
        ntm_idx: torch.Tensor,
        offsets: torch.Tensor,
    ) -> torch.Tensor:
        # 1. Accumulateurs (STM = camp au trait, NTM = adversaire)
        stm_acc = self.ft(stm_idx, offsets) + self.ft_bias
        ntm_acc = self.ft(ntm_idx, offsets) + self.ft_bias

        # 2. Activation SCReLU : clamp(x, 0, 1)^2
        stm_act = torch.clamp(stm_acc, 0.0, 1.0).square()
        ntm_act = torch.clamp(ntm_acc, 0.0, 1.0).square()

        # 3. Concatenation [us, them] puis projection scalaire unique
        hidden = torch.cat([stm_act, ntm_act], dim=1)

        # CORRECTION MAJEURE : la sortie du reseau est normalisee, puis multipliee par
        # SCALE = 400.0 pour obtenir des centipions. Les poids de `out` restent petits
        # (dans [-1.98, +1.98]) meme pour predire +/-2000 cp !
        return self.out(hidden).squeeze(-1) * SCALE

    @torch.no_grad()
    def clip_weights(self) -> None:
        """Meme borne [-1.98, +1.98] que Bullet AdamW : evite tout overflow int16 en AVX2."""
        self.ft.weight.clamp_(-WEIGHT_CLIP, WEIGHT_CLIP)
        self.out.weight.clamp_(-WEIGHT_CLIP, WEIGHT_CLIP)


# ==============================================================================
# 4. EXPORT EXACT AU FORMAT BULLET `quantised.bin` (789 506 OCTETS)
# ==============================================================================
@torch.no_grad()
def export_bullet_quantised_bin(model: ChessBotNNUE, output_path: str | Path) -> None:
    """Exporte un fichier strictement identique a `quantised.bin` de Bullet."""
    model.eval()

    ft_w = np.clip(np.round(model.ft.weight.cpu().numpy() * QA), -32768, 32767).astype("<i2")
    ft_b = np.clip(np.round(model.ft_bias.cpu().numpy() * QA), -32768, 32767).astype("<i2")
    out_w = np.clip(np.round(model.out.weight.squeeze(0).cpu().numpy() * QB), -32768, 32767).astype("<i2")
    out_b = np.clip(np.round(model.out.bias.cpu().numpy() * (QA * QB)), -32768, 32767).astype("<i2")

    assert ft_w.shape == (INPUTS, HIDDEN)
    assert ft_b.shape == (HIDDEN,)
    assert out_w.shape == (2 * HIDDEN,)
    assert out_b.shape == (1,)

    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with open(output_path, "wb") as f:
        ft_w.tofile(f)
        ft_b.tofile(f)
        out_w.tofile(f)
        out_b.tofile(f)

    expected = (INPUTS * HIDDEN + HIDDEN + 2 * HIDDEN + 1) * 2
    actual = output_path.stat().st_size
    assert actual == expected, f"Expected {expected} bytes, wrote {actual}"
    print(f"Exported {output_path} ({actual:,} bytes, max|out_w|={np.max(np.abs(out_w))})")


# ==============================================================================
# 5. LOSS WDL + BOUCLE D'ENTRAINEMENT
# ==============================================================================
def wdl_eval_loss(
    pred_cp: torch.Tensor,
    target_cp: torch.Tensor,
    target_wdl: torch.Tensor,
    wdl_weight: float = 0.0,
) -> torch.Tensor:
    """Loss MSE dans l'espace de probabilite de gain (sigmoid(cp / 400)).

    Pour `lichess_db_eval` (sans resultat de partie), laisser `wdl_weight = 0.0`.
    Pour des donnees self-play avec resultat reel, utiliser `wdl_weight = 0.5`.
    """
    p_pred = torch.sigmoid(pred_cp / SCALE)
    p_eval = torch.sigmoid(target_cp / SCALE)
    p_target = (1.0 - wdl_weight) * p_eval + wdl_weight * target_wdl
    return torch.mean((p_pred - p_target).square())


def train(args: argparse.Namespace) -> None:
    device = torch.device("cuda" if torch.cuda.is_available() and not args.cpu else "cpu")
    print(f"Device: {device}")

    total_records = Path(args.data).stat().st_size // 32
    val_size = min(100_000, max(2048, total_records // 100))
    train_size = total_records - val_size
    print(f"Dataset: {train_size:,} train / {val_size:,} val positions")

    train_ds = BulletDataset(args.data, start=0, count=train_size)
    val_ds = BulletDataset(args.data, start=train_size, count=val_size)

    train_loader = DataLoader(
        train_ds,
        batch_size=args.batch_size,
        shuffle=False,  # Le fichier `.data` est deja melange par `extract_lichess.py --shuffle`
        num_workers=args.workers,
        collate_fn=collate_bullet,
        pin_memory=(device.type == "cuda"),
    )
    val_loader = DataLoader(
        val_ds,
        batch_size=args.batch_size,
        shuffle=False,
        num_workers=0,
        collate_fn=collate_bullet,
    )

    model = ChessBotNNUE(HIDDEN).to(device)
    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-5)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=args.epochs, eta_min=args.lr * 0.01)

    for epoch in range(1, args.epochs + 1):
        model.train()
        train_loss_sum = 0.0
        n_batches = 0

        for stm_idx, ntm_idx, offsets, scores, results in train_loader:
            stm_idx = stm_idx.to(device, non_blocking=True)
            ntm_idx = ntm_idx.to(device, non_blocking=True)
            offsets = offsets.to(device, non_blocking=True)
            scores = scores.to(device, non_blocking=True)
            results = results.to(device, non_blocking=True)

            optimizer.zero_grad(set_to_none=True)
            preds = model(stm_idx, ntm_idx, offsets)
            loss = wdl_eval_loss(preds, scores, results, wdl_weight=args.wdl_weight)
            loss.backward()
            optimizer.step()
            model.clip_weights()

            train_loss_sum += loss.item()
            n_batches += 1

        scheduler.step()

        # Validation + diagnostic de saturation (AVEC `+ model.ft_bias`, corrige !)
        model.eval()
        val_loss_sum = 0.0
        val_batches = 0
        sat_zero = 0.0
        sat_one = 0.0
        with torch.no_grad():
            for stm_idx, ntm_idx, offsets, scores, results in val_loader:
                stm_idx = stm_idx.to(device)
                ntm_idx = ntm_idx.to(device)
                offsets = offsets.to(device)
                scores = scores.to(device)
                results = results.to(device)

                acc = model.ft(stm_idx, offsets) + model.ft_bias
                sat_zero += (acc <= 0.0).float().mean().item()
                sat_one += (acc >= 1.0).float().mean().item()

                preds = model(stm_idx, ntm_idx, offsets)
                val_loss_sum += wdl_eval_loss(preds, scores, results, args.wdl_weight).item()
                val_batches += 1

        print(
            f"Epoch {epoch:2d}/{args.epochs:2d} | "
            f"train_loss={train_loss_sum / max(n_batches, 1):.6f} | "
            f"val_loss={val_loss_sum / max(val_batches, 1):.6f} | "
            f"sat<=0: {sat_zero / max(val_batches, 1) * 100:.1f}% | "
            f"sat>=1: {sat_one / max(val_batches, 1) * 100:.1f}% | "
            f"lr={scheduler.get_last_lr()[0]:.6f}"
        )

    torch.save(model.state_dict(), args.pt_out)
    export_bullet_quantised_bin(model, args.bin_out)


def main() -> None:
    parser = argparse.ArgumentParser(description="Pedagogical PyTorch trainer for ChessBot (768->512)x2->1 SCReLU.")
    parser.add_argument("--data", default="bitboards/nnue/data/lichess_quiet.data", help="Shuffled Bullet .data file")
    parser.add_argument("--epochs", type=int, default=20)
    parser.add_argument("--batch-size", type=int, default=16384)
    parser.add_argument("--lr", type=float, default=1e-3)
    parser.add_argument("--wdl-weight", type=float, default=0.0, help="0.0 for Lichess eval-only, 0.5 with WDL")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--cpu", action="store_true")
    parser.add_argument("--pt-out", default="bitboards/nnue/checkpoints/pytorch_512.pt")
    parser.add_argument("--bin-out", default="bitboards/resources/nnue.bin")
    args = parser.parse_args()
    train(args)


if __name__ == "__main__":
    main()
