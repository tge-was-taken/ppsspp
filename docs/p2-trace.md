# Headless instrumentation for Persona 2 decompilation

This branch adds options to PPSSPPHeadless for runtime analysis of a PSP game. All of them are headless only and leave the normal emulator unchanged. Build with `ninja PPSSPPHeadless` as usual.

## Function entry tracing

- `--trace-funcs=FILE`: list of function start addresses ("0xADDR name" per line). Forces the interpreter, which is about 4x slower than the JIT. Tracing itself adds about 7%.
- `--trace-out=FILE`: after the run, writes per function call counts, up to 4 distinct caller addresses and the argument registers (a0-a3, ra) of the first 4 entries.
- `--trace-log=FILE`, `--trace-log-max=N`: log every entry as `pc from ra a0 a1 a2 a3` in hex (default limit 1000000 entries).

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
