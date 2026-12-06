# Pipeline NNUE Moderne pour ChessBot (`(768 -> 512)x2 -> 1` SCReLU)

Ce dossier regroupe tout le pipeline d'entrainement, d'extraction et de validation pour le réseau NNUE moderne de ChessBot, compatible nativement avec `bitboards/NNUE.c` (accumulateur paresseux + AVX2, **789 506 octets**).

## Contenu du dossier

- `extract_lichess.py` : télécharge en streaming `lichess_db_eval.jsonl.zst`, applique un **filtre strict de positions calmes (*quiet*)** (pas en échec, meilleur coup Stockfish ni capture ni promotion, profondeur >= 18, `|cp| <= 1500`), mélange aléatoirement les positions (`--shuffle`) et les encode directement au format binaire **Bullet `ChessBoard` (32 octets/position)**.
- `bullet_trainer/` : projet Rust configuré pour **Bullet** (`jw1912/bullet`) sur **NVIDIA GTX 1660 Ti**.
- `train_pytorch.py` : version **PyTorch corrigée et commentée** (valeur pédagogique) implémentant exactement la même architecture SCReLU et exportant le même fichier `quantised.bin` (789 506 octets).
- `validate_nnue.py` : inspecte les poids d'un `quantised.bin` et vérifie l'équivalence exacte **au centipion près** entre Python et `chessbot.exe` (AVX2).

---

## Étape 1 — Télécharger, filtrer et mélanger 25M positions calmes Lichess

```powershell
python bitboards/nnue/extract_lichess.py `
    --target 25000000 `
    --output bitboards/nnue/data/lichess_quiet.data `
    --shuffle
```

- Taille sur disque : **~800 Mo** pour 25 millions de positions (au lieu de plusieurs Go en texte).
- Le flag `--shuffle` est **indispensable** car la base Lichess n'est pas mélangée aléatoirement.
- Pour tester rapidement sur 1M positions d'abord, remplacez `--target 25000000` par `--target 1000000`.

---

## Étape 2 — Prérequis Windows pour Bullet (une seule fois)

1. **Rust** : installer via [rustup.rs](https://rustup.rs/) (choisir la toolchain MSVC par défaut).
2. **Visual Studio Build Tools 2022** : cocher la charge de travail *Développement Desktop en C++* (fournit `cl.exe` et le linker MSVC requis par `nvcc` et Rust).
3. **NVIDIA CUDA Toolkit** (12.x) : installer depuis [developer.nvidia.com/cuda-downloads](https://developer.nvidia.com/cuda-downloads) et vérifier dans un nouveau terminal :
   ```powershell
   rustc --version
   nvcc --version
   nvidia-smi
   ```

---

## Étape 3 — Entraîner le réseau sur GTX 1660 Ti avec Bullet

```powershell
cd bitboards/nnue/bullet_trainer
cargo run --release -- ../data/lichess_quiet.data 40 0.0
```

- **Paramètres** :
  - `../data/lichess_quiet.data` : dataset filtré et mélangé.
  - `40` : nombre de *superbatches* (~100M positions vues par superbatch, ~15–25 min sur GTX 1660 Ti).
  - `0.0` : proportion WDL (`0.0` pour `lichess_db_eval` qui ne contient que les scores Stockfish ; passer à `0.5` si vous ajoutez des parties self-play avec résultat réel).
- **Sortie** : Bullet sauvegarde automatiquement un checkpoint tous les 10 superbatches dans `checkpoints/chessbot-512-<sb>/quantised.bin`.

---

## Étape 4 — Valider et activer le réseau dans ChessBot

1. **Vérifier les poids et la parité exacte Python ↔ C (AVX2)** :
   ```powershell
   python bitboards/nnue/validate_nnue.py `
       bitboards/nnue/bullet_trainer/checkpoints/chessbot-512-40/quantised.bin `
       --engine bitboards/build/Release/chessbot.exe
   ```
2. **Installer comme réseau par défaut** (auto-chargé par `chessbot.exe` au démarrage) :
   ```powershell
   copy bitboards/nnue/bullet_trainer/checkpoints/chessbot-512-40/quantised.bin bitboards/resources/nnue.bin
   ```
3. **Tester le gain Elo NNUE vs HCE avec `fastchess`** (aucune recompilation requise, simple option UCI !) :
   ```powershell
   fastchess `
       -engine cmd=bitboards/build/Release/chessbot.exe name=NNUE option.UseNNUE=true option.EvalFile=bitboards/resources/nnue.bin `
       -engine cmd=bitboards/build/Release/chessbot.exe name=HCE  option.UseNNUE=false `
       -each tc=8+0.08 option.Hash=32 `
       -openings file=bitboards/test_pos_dataset_opening.txt format=epd order=random `
       -concurrency 4 -rounds 500 -repeat `
       -sprt elo0=0 elo1=20 alpha=0.05 beta=0.05
   ```
