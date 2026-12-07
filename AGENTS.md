# AGENTS.md — brasslua

## Role & Boundaries

`brasslua` is a Lua 5.4 tiered JIT/AOT compiler and runtime built on `brass`, with an optional `brasslua_bronze` bridge that runs Lua inside an active `bronze` JavaScript realm.

- **One-Heap rule**: all Lua heap objects (tables, strings, closures, upvalues, coroutines, userdata, boxed 64-bit integers) allocate directly on `brass::gc::Heap` and share `bronze::Value` NaN-box GC tags (`0xFFF1`, `0xFFF2`, `0xFFF8`, `0xFFFB`).
- **Execution tiers**: `--tier=interp`, `--tier=baseline`, `--tier=auto` (optimizing JIT + OSR), plus AOT object emission (`--emit-obj`).
- **Boundaries**: `brasslua` owns the Lua frontend, MIR lowering, Lua 5.4 stdlib, CLI, and `bronze` bridge; codegen and GC live in `brass`.

## Build & Test

Requires CMake 3.24+, Ninja, and a C++20 compiler. Dependencies (`brass`, and `bronze` when `BRASSLUA_ENABLE_BRONZE=ON`) resolve via `cmake/bro_deps.cmake` from sibling `../<name>` trees or `main`.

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
| `BRASSLUA_ENABLE_BRONZE` | `ON` (top-level) | Builds `brasslua_bronze` (`brasslua::bronze`) and `brasslua_bronze_tests` |
| `BRASSLUA_BUILD_TESTS` | `ON` (top-level) | Builds test executables and registers CTest suites |
| `BRO_COMPILE_JOBS` / `BRO_LINK_JOBS` | `4` / `2` (top-level) | Ninja `JOB_POOLS` capping parallel compile and link memory |
| `brasslua` (`brasslua::brasslua`) | Static lib | Core Lua 5.4 compiler, MIR lowering, and runtime |
| `brasslua_bronze` (`brasslua::bronze`) | Static lib | Shared-heap JS↔Lua bridge over `bronze_runtime_shared` |
| `brasslua_cli` (`OUTPUT_NAME brasslua`) | Executable | Standalone CLI runner and AOT compiler |
| `brasslua_tests` | Executable | CTest `brasslua_unit_and_oracle_tests` (unit + Lua 5.4/LuaJIT oracle) |
| `brasslua_bronze_tests` | Executable | CTest `brasslua_bronze_bridge_tests` (JS↔Lua shared-heap bridge) |

## Repository Layout

```
include/brasslua/   Public headers (runtime.h, value.h, lua_table.h, ast.h, abi.h, bronze_bridge.h)
src/lex/            Lexer
src/parse/          Parser
src/sema/           AST walk, symbol resolution, type/shape inference
src/codegen/        Brass MIR lowering (mir_lowering*.cpp) and tiered JIT/AOT runner
src/runtime/        GC heap integration, runtime ABI, pattern engine, Lua 5.4 stdlib
src/bronze/         Shared-heap HostBridge and JS↔Lua conversions (bronze_bridge.cpp)
src/cli/            CLI entry point (main.cpp)
tests/              Unit, oracle, and Bronze bridge tests
benchmarks/         16-workload comparison harness (run_benchmarks.sh)
```

## Load-Bearing Invariants

- **One-Heap & NaN-box compatibility**: never introduce a separate Lua GC heap or diverge from `bronze::Value` GC reference tags; `RuntimeState::attachExternalHeap` relies on exact tag and layout parity.
- **MSVC `extern "C"` exceptions (`/EHc-`)**: Lua `error()` throws a C++ exception across `extern "C"` runtime ABI entry points (`brasslua_rt_call`, table/arithmetic slow paths) to `pcall`. Every target catching Lua errors must call `brasslua_extern_c_may_throw(<target>)` so MSVC retains unwind tables.
- **Bounded parallelism**: preserve the top-level `BRO_COMPILE_JOBS=4` and `BRO_LINK_JOBS=2` Ninja job pools.
- **File size limit**: keep every source and header file strictly under 1,000 lines; decompose growing modules.
- **Ecosystem workflow**: edit sibling repos (`brass`, `bronze`) in `../<name>`, never under `_deps/<name>-src/`. Ecosystem dependencies track `main` via `cmake/bro_deps.cmake` (release tags lock commits via `cmake/bro_lock.cmake`).
