# brasslua: Agent Instructions

## Role & Boundaries

`brasslua` is a Lua 5.4 tiered JIT/AOT compiler and runtime built on `brass`. It is an example of a language front end on brass and a second workload for brass's optimiser and GC; bro does not use it.

- **On brass's heap**: all Lua heap objects (tables, strings, closures, upvalues, coroutines, userdata, boxed 64-bit integers) allocate on `brass::gc::Heap`, with NaN-box GC reference tags (`0xFFF1`, `0xFFF2`, `0xFFF8`, `0xFFFB`).
- **Execution tiers**: `--tier=interp`, `--tier=baseline`, `--tier=auto` (optimizing JIT + OSR), plus AOT object emission (`--emit-obj`).
- **Boundaries**: `brasslua` owns the Lua frontend, MIR lowering, Lua 5.4 stdlib and CLI; codegen and GC live in `brass`. Embedders reach Lua through `runtime.h` (`evalLuaSource`, `RuntimeState`, `HostBridge`).

## Build & Test

Requires CMake 3.24+, Ninja, and a C++20 compiler. `brass` resolves via `cmake/bro_deps.cmake` from a sibling `../brass` tree or `main`.

```bash
# Linux / macOS (Ninja)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure

# Windows (MSVC)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl
cmake --build build
ctest --test-dir build -C Release --output-on-failure
```

Oracle tests in `brasslua_tests` automatically diff against `lua5.4` and `luajit` when installed on `PATH`.

## CMake Options & Targets

| Option / Target | Default / Type | Purpose |
|---|---|---|
| `BRASSLUA_BUILD_TESTS` | `ON` (top-level) | Builds the test executables and registers their CTest suites |
| `BRO_COMPILE_JOBS` / `BRO_LINK_JOBS` | `4` / `2` (top-level) | Ninja `JOB_POOLS` capping parallel compile and link memory |
| `brasslua` (`brasslua::brasslua`) | Static lib | Core Lua 5.4 compiler, MIR lowering, and runtime |
| `brasslua_cli` (`OUTPUT_NAME brasslua`) | Executable | Standalone CLI runner and AOT compiler |
| `brasslua_tests` | Executable | CTest `brasslua_unit_and_oracle_tests` (unit + Lua 5.4/LuaJIT oracle) |
| `brasslua_fuzz_tests` | Executable | CTest `brasslua_diff_fuzz_tests` (cross-tier, AOT, and parser fuzzing) |

## Repository Layout

```
include/brasslua/   Public headers (runtime.h, value.h, lua_table.h, ast.h, abi.h)
src/lex/            Lexer
src/parse/          Parser
src/sema/           AST walk, symbol resolution, type/shape inference
src/codegen/        Brass MIR lowering (mir_lowering*.cpp) and tiered JIT/AOT runner
src/runtime/        GC heap integration, runtime ABI, pattern engine, Lua 5.4 stdlib
src/cli/            CLI entry point (main.cpp)
tests/              Unit, Lua 5.4/LuaJIT oracle, and differential fuzz tests
benchmarks/         16-workload comparison harness (run_benchmarks.sh)
```

## Load-Bearing Invariants

- **MSVC `extern "C"` exceptions (`/EHc-`)**: Lua `error()` throws a C++ exception across `extern "C"` runtime ABI entry points (`brasslua_rt_call`, table/arithmetic slow paths) to `pcall`. Every target catching Lua errors must call `brasslua_extern_c_may_throw(<target>)` so MSVC retains unwind tables.
- **Bounded parallelism**: preserve the top-level `BRO_COMPILE_JOBS=4` and `BRO_LINK_JOBS=2` Ninja job pools.
- **File size limit**: keep every source and header file strictly under 1,000 lines; decompose growing modules.
- **Ecosystem workflow**: edit `brass` in `../brass`, never under `_deps/brass-src/`. Ecosystem dependencies track `main` via `cmake/bro_deps.cmake` (release tags lock commits via `cmake/bro_lock.cmake`).
