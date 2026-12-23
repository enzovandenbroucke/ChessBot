"""Script PyTorch pedagogique pour ChessBot NNUE v2 : (768x4hm -> 768)x2 -> 8 SCReLU.

NOTE : Pour l'entrainement reel sur GTX 1660 Ti, privilegiez le trainer Bullet dans
`bitboards/nnue/bullet_trainer/` (beaucoup plus rapide sur GPU).
Ce script implemente exactement la meme architecture v2 que Bullet et exporte le meme
fichier binaire `quantised.bin` (4 744 720 octets) charge directement par `bitboards/NNUE.c` :

  1. 4 King Input Buckets avec symetrie horizontale (`ChessBucketsMirrored`) :
     - Si le roi d'une perspective est sur les colonnes e..h (`ksq % 8 > 3`), toutes les
       cases de cette perspective sont miroitables horizontalement (`sq ^ 7`).
     - Bucket 0 = roi roque/coin (a1,b1,a2,b2), 1 = centre (c1,d1,c2,d2),
       2 = roi actif (rangees 3-4), 3 = roi avance (rangees 5-8).
  2. Factoriser partage (`l0f` de taille 768 x 768) :
     - Additionne a chaque bucket de `l0w` pendant l'entrainement, puis fusionne dans `l0w`
       a l'export -> les buckets rares heritent des poids generaux sans aucun surcout en C !
  3. 8 Output Buckets (`MaterialCount<8>`) :
     - `bucket = (nb_pieces - 2) // 4` dans `0..7` (finale profonde -> ouverture complete).
"""
from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
from torch.utils.data import DataLoader, Dataset

BASE_INPUTS = 768
NUM_INPUT_BUCKETS = 4
TOTAL_INPUTS = BASE_INPUTS * NUM_INPUT_BUCKETS  # 3072
HIDDEN = 768
NUM_OUTPUT_BUCKETS = 8
QA = 255
QB = 64
SCALE = 400.0

KING_BUCKET = [
    0, 0, 1, 1, 1, 1, 0, 0,
    0, 0, 1, 1, 1, 1, 0, 0,
    2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
]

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


def decode_bullet_batch_v2(records: np.ndarray):
    """Decode un batch Bullet `.data` en features ChessBucketsMirrored (0..3071) + output buckets (0..7)."""
    batch_size = len(records)
    stm_indices: list[int] = []
    ntm_indices: list[int] = []
    offsets: list[int] = []
    out_buckets = np.empty(batch_size, dtype=np.int64)

    occs = records["occ"]
    pcs_arr = records["pcs"]
    ksqs = records["ksq"]
    opp_ksqs = records["opp_ksq"]

    for b in range(batch_size):
        offsets.append(len(stm_indices))
        occ = int(occs[b])
        pcs = pcs_arr[b]
        stm_k = int(ksqs[b])
        ntm_k = int(opp_ksqs[b])

        stm_flip = 7 if (stm_k & 7) > 3 else 0
        ntm_flip = 7 if (ntm_k & 7) > 3 else 0
        stm_boff = KING_BUCKET[stm_k] * 768
        ntm_boff = KING_BUCKET[ntm_k] * 768

        idx = 0
        while occ:
            lsb = occ & -occ
            sq = lsb.bit_length() - 1
            occ ^= lsb

            byte_val = int(pcs[idx >> 1])
            nibble = (byte_val >> 4) if (idx & 1) else (byte_val & 0x0F)
            rel_color = (nibble >> 3) & 1
            pt = nibble & 0x07

            stm_base = rel_color * 384 + pt * 64 + sq
            ntm_base = (rel_color ^ 1) * 384 + pt * 64 + (sq ^ 56)
            stm_indices.append(stm_boff + (stm_base ^ stm_flip))
            ntm_indices.append(ntm_boff + (ntm_base ^ ntm_flip))
            idx += 1

        out_buckets[b] = min(NUM_OUTPUT_BUCKETS - 1, max(0, (idx - 2) // 4))

    scores = torch.from_numpy(records["score"].astype(np.float32))
    results = torch.from_numpy(records["result"].astype(np.float32) * 0.5)
    return (
        torch.tensor(stm_indices, dtype=torch.long),
        torch.tensor(ntm_indices, dtype=torch.long),
        torch.tensor(offsets, dtype=torch.long),
        torch.from_numpy(out_buckets),
        scores,
        results,
    )


class BulletDataset(Dataset):
    def __init__(self, data_path: str | Path, start: int = 0, count: int | None = None):
        all_records = np.memmap(data_path, dtype=RECORD_DTYPE, mode="r")
        end = len(all_records) if count is None else min(len(all_records), start + count)
        self.records = all_records[start:end]

    def __len__(self) -> int:
        return len(self.records)

    def __getitem__(self, idx: int):
        return self.records[idx]


def collate_bullet_v2(batch: list[np.void]):
    return decode_bullet_batch_v2(np.asarray(batch, dtype=RECORD_DTYPE))


class ChessBotNNUEv2(nn.Module):
    def __init__(self, hidden: int = HIDDEN):
        super().__init__()
        # Factoriser partage (768 x hidden) + poids par king bucket (3072 x hidden)
        self.l0f = nn.EmbeddingBag(BASE_INPUTS, hidden, mode="sum", sparse=False)
        self.l0w = nn.EmbeddingBag(TOTAL_INPUTS, hidden, mode="sum", sparse=False)
        self.l0b = nn.Parameter(torch.zeros(hidden))
        # 8 tetes de sortie (MaterialCount<8>)
        self.l1 = nn.Linear(2 * hidden, NUM_OUTPUT_BUCKETS)

        nn.init.zeros_(self.l0f.weight)
        nn.init.uniform_(self.l0w.weight, -0.05, 0.05)
        nn.init.uniform_(self.l1.weight, -0.05, 0.05)
        nn.init.zeros_(self.l1.bias)

    def forward(
        self,
        stm_idx: torch.Tensor,
        ntm_idx: torch.Tensor,
        offsets: torch.Tensor,
        out_buckets: torch.Tensor,
    ) -> torch.Tensor:
        # Somme des poids bucketises + factoriser partage (idx % 768)
        stm_acc = self.l0w(stm_idx, offsets) + self.l0f(stm_idx % BASE_INPUTS, offsets) + self.l0b
        ntm_acc = self.l0w(ntm_idx, offsets) + self.l0f(ntm_idx % BASE_INPUTS, offsets) + self.l0b

        stm_act = torch.clamp(stm_acc, 0.0, 1.0).square()
        ntm_act = torch.clamp(ntm_acc, 0.0, 1.0).square()
        hidden = torch.cat([stm_act, ntm_act], dim=1)

        # Selectionne la sortie correspondant au bucket materiel de chaque position
        all_outs = self.l1(hidden)  # [B, 8]
        selected = all_outs.gather(1, out_buckets.unsqueeze(1)).squeeze(1)
        return selected * SCALE

    @torch.no_grad()
    def clip_weights(self) -> None:
        # Meme contrainte que Bullet : |l0w + l0f| <= 1.98 et |l1.weight| <= 1.98
        self.l0w.weight.clamp_(-0.99, 0.99)
        self.l0f.weight.clamp_(-0.99, 0.99)
        self.l1.weight.clamp_(-1.98, 1.98)


@torch.no_grad()
def export_bullet_v2_quantised_bin(model: ChessBotNNUEv2, output_path: str | Path) -> None:
    """Fusionne l0f dans l0w et exporte exactement le format Bullet v2 (4 744 720 octets)."""
    model.eval()
    l0w = model.l0w.weight.cpu().numpy()  # [3072, 768]
    l0f = np.tile(model.l0f.weight.cpu().numpy(), (NUM_INPUT_BUCKETS, 1))  # [3072, 768]
    folded_ft_w = np.clip(np.round((l0w + l0f) * QA), -32768, 32767).astype("<i2")
    ft_b = np.clip(np.round(model.l0b.cpu().numpy() * QA), -32768, 32767).astype("<i2")
    # PyTorch Linear.weight est deja [NUM_OUTPUT_BUCKETS, 2 * HIDDEN] = layout transpose Bullet !
    out_w = np.clip(np.round(model.l1.weight.cpu().numpy() * QB), -32768, 32767).astype("<i2")
    out_b = np.clip(np.round(model.l1.bias.cpu().numpy() * (QA * QB)), -32768, 32767).astype("<i2")

    assert folded_ft_w.shape == (TOTAL_INPUTS, HIDDEN)
    assert ft_b.shape == (HIDDEN,)
    assert out_w.shape == (NUM_OUTPUT_BUCKETS, 2 * HIDDEN)
    assert out_b.shape == (NUM_OUTPUT_BUCKETS,)

    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with open(output_path, "wb") as f:
        folded_ft_w.tofile(f)
        ft_b.tofile(f)
        out_w.tofile(f)
        out_b.tofile(f)

    expected = (TOTAL_INPUTS * HIDDEN + HIDDEN + NUM_OUTPUT_BUCKETS * 2 * HIDDEN + NUM_OUTPUT_BUCKETS) * 2
    actual = output_path.stat().st_size
    assert actual == expected, f"Expected {expected} bytes, wrote {actual}"
    print(f"Exported NNUE v2 to {output_path} ({actual:,} bytes, max|out_w|={np.max(np.abs(out_w))})")


def wdl_eval_loss(pred_cp: torch.Tensor, target_cp: torch.Tensor, target_wdl: torch.Tensor, wdl_weight: float = 0.0):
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

    train_loader = DataLoader(
        BulletDataset(args.data, 0, train_size),
        batch_size=args.batch_size,
        shuffle=False,
        num_workers=args.workers,
        collate_fn=collate_bullet_v2,
        pin_memory=(device.type == "cuda"),
    )
    val_loader = DataLoader(
        BulletDataset(args.data, train_size, val_size),
        batch_size=args.batch_size,
        shuffle=False,
        num_workers=0,
        collate_fn=collate_bullet_v2,
    )

    model = ChessBotNNUEv2(HIDDEN).to(device)
    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-5)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=args.epochs, eta_min=args.lr * 0.01)

    for epoch in range(1, args.epochs + 1):
        model.train()
        loss_sum = 0.0
        batches = 0
        for stm_idx, ntm_idx, offsets, ob, scores, results in train_loader:
            stm_idx = stm_idx.to(device, non_blocking=True)
            ntm_idx = ntm_idx.to(device, non_blocking=True)
            offsets = offsets.to(device, non_blocking=True)
            ob = ob.to(device, non_blocking=True)
            scores = scores.to(device, non_blocking=True)
            results = results.to(device, non_blocking=True)

            optimizer.zero_grad(set_to_none=True)
            preds = model(stm_idx, ntm_idx, offsets, ob)
            loss = wdl_eval_loss(preds, scores, results, args.wdl_weight)
            loss.backward()
            optimizer.step()
            model.clip_weights()
            loss_sum += loss.item()
            batches += 1

        scheduler.step()
        model.eval()
        val_loss = 0.0
        val_b = 0
        with torch.no_grad():
            for stm_idx, ntm_idx, offsets, ob, scores, results in val_loader:
                preds = model(stm_idx.to(device), ntm_idx.to(device), offsets.to(device), ob.to(device))
                val_loss += wdl_eval_loss(preds, scores.to(device), results.to(device), args.wdl_weight).item()
                val_b += 1

        print(
            f"Epoch {epoch:2d}/{args.epochs:2d} | "
            f"train_loss={loss_sum / max(batches, 1):.6f} | "
            f"val_loss={val_loss / max(val_b, 1):.6f} | "
            f"lr={scheduler.get_last_lr()[0]:.6f}"
        )

    torch.save(model.state_dict(), args.pt_out)
    export_bullet_v2_quantised_bin(model, args.bin_out)


def main() -> None:
    parser = argparse.ArgumentParser(description="Pedagogical PyTorch trainer for ChessBot NNUE v2.")
    parser.add_argument("--data", default="bitboards/nnue/data/lichess_quiet.data")
    parser.add_argument("--epochs", type=int, default=20)
    parser.add_argument("--batch-size", type=int, default=16384)
    parser.add_argument("--lr", type=float, default=1e-3)
    parser.add_argument("--wdl-weight", type=float, default=0.0)
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--cpu", action="store_true")
    parser.add_argument("--pt-out", default="bitboards/nnue/checkpoints/pytorch_v2_768.pt")
    parser.add_argument("--bin-out", default="bitboards/resources/nnue_v2.bin")
    args = parser.parse_args()
    train(args)


if __name__ == "__main__":
    main()
