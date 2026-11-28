# Headless instrumentation for Persona 2 decompilation

This branch adds options to PPSSPPHeadless for runtime analysis of a PSP game. All of them are headless only and leave the normal emulator unchanged, except `--trace-funcs` and `--trace-session`, which PPSSPPSDL also takes. Build with `ninja PPSSPPHeadless` as usual.

## Function entry tracing

- `--trace-funcs=FILE`: list of function start addresses ("0xADDR name" per line). Forces the interpreter, which is about 4x slower than the JIT. Tracing itself adds about 7%.
- `--trace-out=FILE`: after the run, writes per function call counts, up to 4 distinct caller addresses and the argument registers (a0-a3, ra) of the first 4 entries.
- `--trace-log=FILE`, `--trace-log-max=N`: log every entry as `pc from ra a0 a1 a2 a3` in hex (default limit 1000000 entries).

- `--trace-session=DIR` (with `--trace-funcs`, headless and SDL): writes every entry to `DIR/trace-NN.bin.zst` (NN counts game boots in the same DIR) and the per function counts to `counts-NN.tsv` when the game stops. Lines appended to `DIR/tags.in` (`wall_time<TAB>text`) are read about every 6 vblanks and recorded as tag records, listed with their emulated time in `tags-NN.tsv`.

Session file: zstd stream, 16 byte header (`P2FTRC01`, u32 record size 24, u32 version 1), then little endian records `u64 time_us, u32 func, u32 from, u32 ra, u32 count`. time_us is emulated time. count > 1 means that many identical entries in a row. func = 0 is a tag, with the tag id in from.

An entry is a jump, branch or call that reaches a listed start. Straight-line fallthrough from the previous function is not counted. Caller addresses are unreliable for thread entries and HLE callbacks. Code: Core/MIPS/MIPSFuncTrace.cpp.

## Save states and memory writes

- `--save-state-at=SECONDS:FILE,...`: save states at the given emulated times. Cannot be combined with `--save-state`.
- `--poke=SECONDS:ADDR:VALUE[:WIDTH],...`: write memory at an emulated time. Width is 1, 2 or 4 (default 4).
- `--poke-at-pc=PC:ADDR:VALUE[:WIDTH],...`: write memory the first time the interpreter executes PC. Forces the interpreter.

Pokes invalidate the instruction cache at the address, so code patches work. Each applied poke prints a line to stderr. Together with `--press` and `--state` these let a run jump straight to a game mode or map, then save a state for later runs under the JIT. Code: Core/MIPS/MIPSPoke.cpp.

## Function vectors (capture and replay)

Capture records the inputs and outputs of calls to chosen functions from a running game. Replay runs the same calls against the game's own code or against a replacement compiled to a PSP ELF, and compares the results.

- `--vectors-funcs=FILE`: functions to capture ("0xADDR name" per line). Needs `--vectors-out`.
- `--vectors-out=FILE`: JSON Lines output, one object per call.
- `--vectors-max-per-func=N`: distinct vectors kept per function (default 16).
- `--vectors-include-stack`: also record writes to the stack below the entry sp.
- `--replay-vectors=FILE`: replay instead of running the game. Use with `--state=ABSOLUTE_PATH`.
- `--replay-object=FILE:HEXADDR`: candidate code (ELF or raw binary) called at HEXADDR. If omitted, the game's own code at the entry address is used.
- `--replay-func=HEX`: replay only vectors with this entry address.

Each vector holds argument registers, stack reads, saved registers, k0, VFPU state and the memory the function read and wrote.

## Typical use

1. Boot the game with `--poke-at-pc` or `--poke` to reach a scene, and `--save-state-at` to save it.
2. Run from that state with `--vectors-funcs` to capture vectors.
3. Build a candidate function and run `--replay-vectors` with `--replay-object` to check it matches.
