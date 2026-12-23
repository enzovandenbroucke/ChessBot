# Pipeline NNUE Moderne pour ChessBot (v1 & v2 SCReLU + Self-Play Datagen)

`bitboards/NNUE.c` détecte automatiquement le format du fichier binaire Bullet `quantised.bin` au chargement (avec **Finny Tables** et noyaux AVX2 déroulés 4×) :

| Version | Architecture | Taille | Détails |
| :--- | :--- | :---: | :--- |
| **NNUE v1** | `(768 → 512)×2 → 1` SCReLU | ~790 Ko | `Chess768` |
| **NNUE v2** | **`(768×4hm → 768)×2 → 8` SCReLU** | **~4,52 Mo** | **4 King Input Buckets (miroir horizontal) + Factoriser `l0f` + Output Factoriser `l1s` + 8 Output Buckets (`MaterialCount<8>`)** |

Les deux versions fonctionnent avec le **même binaire `chessbot.exe`** (pratique pour tester directement `v2` vs `v1` en SPRT via `option.EvalFile`).

---

## Contenu du dossier

- `../datagen.c` (`build/Release/datagen.exe`) : générateur multi-thread de parties en **self-play** au format binaire 32 octets Bullet (`.data`) avec **score de recherche + vrai résultat WDL (`0 / 0.5 / 1`)**.
- `mix_and_split.py` : vérifie, mixe, mélange (en RAM ou par seaux externes pour > 45M positions) et sépare un jeu d'entraînement (`train_v2.data`) et un jeu de validation inédit (`val_v2.data`).
- `extract_lichess.py` : extrait et mélange des positions calmes depuis `lichess_db_eval.jsonl.zst` vers le format Bullet `.data`.
- `bullet_trainer/` : projet Rust **Bullet CUDA** (`NNUE v2` : `ChessBucketsMirrored` + `l0f` + Output Factoriser `l1s` + `MaterialCount<8>` + support validation set `test_set`).
- `train_pytorch.py` : équivalent pédagogique en **PyTorch** pour l'architecture **NNUE v2**.
- `validate_nnue.py` : auto-détecte v1 ou v2, inspecte les poids/biais par bucket et vérifie la parité exacte **à 0 cp** entre Python et `chessbot.exe` (AVX2).

---

## Workflow complet : Self-Play Datagen + Entraînement NNUE v2

### 1. Générer les données de self-play (`datagen.exe`)

Compiler (déjà fait par `build.ps1 -Target all -Native`) :
```powershell
.\bitboards\build.ps1 -Target datagen -Native
```

Lancer la génération (ex. **25M positions** à `5 000` nœuds/coup, ~3M pos/h sur 7–8 threads ; `Ctrl-C` sauvegarde proprement toutes les parties terminées, et `--append` permet de reprendre en plusieurs sessions) :
```powershell
.\bitboards\build\Release\datagen.exe `
    --eval bitboards/resources/nnue.bin `
    --output bitboards/nnue/data/selfplay_v18.data `
    --positions 25000000 `
    --threads 7 `
    --nodes 5000
```
*(Astuce : passer `--nodes 4000` accélère encore d'environ +25% tout en gardant profondeur 7–9 ; vous pouvez interrompre avec `Ctrl-C` et reprendre plus tard en ajoutant `--append`.)*

### 2. Vérifier, mixer (`selfplay + Lichess`) et créer le split Train / Validation

```powershell
python bitboards/nnue/mix_and_split.py `
    --input bitboards/nnue/data/selfplay_v18.data `
    --input bitboards/nnue/data/lichess_quiet.data `
    --train-output bitboards/nnue/data/train_v2.data `
    --val-output bitboards/nnue/data/val_v2.data `
    --val-count 250000
```
*(Pour du 100% self-play dès que `selfplay_v18.data` dépasse 25–30M positions, retire simplement la ligne `--input bitboards/nnue/data/lichess_quiet.data` et passe `wdl = 0.50` à l'étape suivante.)*

### 3. Entraîner NNUE v2 sur GPU (Bullet CUDA + Validation Set)

```powershell
cd C:\Users\vande\Desktop\Chessbot\bitboards\nnue\bullet_trainer
cargo run --release -- ../data/train_v2.data 12 0.0 ../data/val_v2.data
```
- `12` superbatches (`~50M` pos/superbatch ≈ 15 époques sur un mix 40M positions ; checkpoints sauvegardés tous les **2 superbatches**).
- `0.0` = poids WDL recommandé lorsqu'on mélange des positions Lichess (sans résultat WDL réel) et du self-play : `wdl = 0.0` préserve l'échelle des scores en centipions sans gonfler la variance. (Réserver un `wdl > 0` — par ex. `0.25–0.50` — à un dataset 100 % self-play issu d'un livre d'ouvertures équilibré, avec contrôle de la validation loss.)
- Surveille la **validation loss** affichée à chaque superbatch et sélectionne le checkpoint au minimum de validation (pas d'overfitting !).

### 4. Valider et tester NNUE v2 vs NNUE v1 en SPRT (`fastchess`)

1. **Vérifier les poids et la parité exacte Python ↔ C (AVX2)** :
   ```powershell
   python bitboards/nnue/validate_nnue.py `
       bitboards/nnue/bullet_trainer/checkpoints/chessbot-v2-768-20/quantised.bin `
       --engine bitboards/build/Release/chessbot.exe
   ```
2. **Copier le meilleur checkpoint dans `resources/`** :
   ```powershell
   copy bitboards/nnue/bullet_trainer/checkpoints/chessbot-v2-768-20/quantised.bin bitboards/resources/nnue_v2.bin
   ```
3. **SPRT direct `NNUE v2` vs `NNUE v1` sur le même `chessbot.exe`** :
   ```powershell
   fastchess `
     -engine cmd=bitboards\build\Release\chessbot.exe name=NNUE-v2 option.UseNNUE=true option.EvalFile=bitboards/resources/nnue_v2.bin `
     -engine cmd=bitboards\build\Release\chessbot.exe name=NNUE-v1 option.UseNNUE=true option.EvalFile=bitboards/resources/nnue.bin `
     -each tc=5+0.05 option.Hash=32 `
     -openings file=bitboards\test_pos_dataset_opening.txt format=epd order=random `
     -concurrency 4 -rounds 500 -repeat `
     -draw movenumber=40 movecount=8 score=10 -resign movecount=3 score=600 `
     -sprt elo0=0 elo1=20 alpha=0.05 beta=0.05
   ```
4. **Une fois le SPRT validé, remplacer le réseau par défaut** :
   ```powershell
   copy bitboards/resources/nnue_v2.bin bitboards/resources/nnue.bin
   ```

---

## Résultats validés (NNUE v2 en production)

- **Dataset** : `39,75M` positions d'entraînement + `250k` validation (`25M lichess_quiet.data` + `15M selfplay_v18.data`), 12 superbatches, `wdl = 0.0`, `max|outW| = 104 ≤ 127` (fast-path AVX2 actif), **0 cp d'écart** Python ↔ C (AVX2).
- **SPRT `5+0.05s` (`[0, 20]`) vs NNUE v1** : **`+65.75 ± 35.11 Elo`** (`113W / 85D / 64L`, `59.35%`, `LOS 99.99%`, `LLR +2.96`, H1 accepté en 262 parties).
- **Gauntlet CCRL calibré (`300` parties `5+0.05s`, 0 forfait)** :
  - vs **Halogen 10** (3194 CCRL Blitz) : **`64.5%`** (`58W / 13D / 29L`, `+104 Elo`, ~3298)
  - vs **Stash 34.0** (3328 CCRL Blitz) : **`51.0%`** (`41W / 20D / 39L`, `+7 Elo`, ~3335)
  - vs **Stockfish 18 `UCI_Elo=3190`** : **`37.0%`** (`24W / 26D / 50L`)
  - **Estimation CCRL Blitz MLE (Halogen 10 + Stash 34.0)** : **`3317 ± 46 Elo`** *(IC 95 % : `3272–3363`)*.
