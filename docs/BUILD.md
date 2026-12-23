# Native build

I use Windows x64, MinGW-w64 GCC with pthread support, and PowerShell. The code
uses GNU extensions; the older calibration runner also uses Windows process APIs.
I haven't tested native builds with MSVC or Linux.

Put the compiler's `bin` directory on PATH for both compilation and execution.
From the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release -Native
powershell -NoProfile -ExecutionPolicy Bypass -File .\test.ps1 -Configuration Release -Extended
```

`ExecutionPolicy Bypass` applies only to that PowerShell process. If scripts are
already permitted, you can use `.\build.ps1` and `.\test.ps1` directly.

## Targets and options

| Target | Output | Purpose |
| --- | --- | --- |
| `uci` | `chessbot.exe` | Native UCI engine (v18 with NNUE v1/v2 & classical fallback) |
| `datagen` | `datagen.exe` | Multi-threaded self-play Bullet `.data` generator |
| `tests` | `engine-tests.exe`, `staged-picker-tests.exe` | Engine checks, NNUE parity, staged picker checks and reference perft |
| `compare` | `compare.exe` | Older multithreaded Stockfish calibration runner |
| `gen-header` | `gen-header.exe` | Convert text tables into C headers |

`all` builds every target above. Outputs go to `build/Release/` or `build/Debug/`.
Portable Release builds use `-std=gnu11 -Wall -Wextra -O3 -DNDEBUG`; passing
`-Native` adds `-march=native -flto=auto`, enabling AVX2/BMI2 instructions for
the NNUE SIMD kernels. Debug builds use `-O0 -g` with assertions enabled.

```powershell
.\build.ps1 -Target uci -Configuration Release -Native
.\build.ps1 -Target datagen -Configuration Release -Native
.\build.ps1 -Target tests -Configuration Debug
.\build.ps1 -Compiler 'C:\path\to\gcc.exe'
```

Compilation doesn't run the programs. Use `test.ps1` and `tests/uci_tests.py`
for verification, the [browser guide](WEB.md) for WebAssembly,
[nnue/README.md](../nnue/README.md) for training NNUE weights, and
[METRICS.md](METRICS.md) for historical version benchmarks.

## NNUE weights and UCI options

`chessbot.exe` loads `resources/nnue.bin` by default (relative to the working
directory or executable directory) and auto-detects both NNUE v1 and NNUE v2
Bullet `quantised.bin` files. Binary `.bin` networks in `resources/` are ignored
by Git; see [nnue/README.md](../nnue/README.md) to train or export one.

Supported UCI options:

| Option | Default | Notes |
| --- | --- | --- |
| `Hash` | `64` MiB | Transposition table size |
| `Threads` | `1` | Single-threaded search (`1`) |
| `Move Overhead` | `30` ms | Safety margin subtracted from clock allocation |
| `UseNNUE` | `true` | Falls back to classical PeSTO HCE when `false` or no network is loaded |
| `EvalFile` | `resources/nnue.bin` | Path to a Bullet v1 or v2 quantized network |

## Calibration resources

The older runner uses `stockfish.exe` and `test_pos_dataset_normal.txt` from the
working directory. Run it from the repository root:

```powershell
.\build\Release\compare.exe
```

Its settings are in `CompareThread.c`: v17, 500 games, four workers,
3 seconds + 50 ms per move, Stockfish at 2770 Elo. For new comparisons I use
`metrics.ps1`, which exposes these settings as command-line options.

An opening book is optional. The native loader looks for `resources/komodo.bin`,
or a path set with:

```powershell
$env:CHESSBOT_BOOK = 'C:\path\to\book.bin'
```

Without a book, the engine searches normally. Books and Stockfish executables
are not bundled. Attack and evaluation tables are already compiled into the
engine; the generation tools don't need to run before building.
