# brasslua

A Lua 5.4 JIT/AOT compiler and runtime built on [brass](https://github.com/wlejon/brass). Part of the [bro ecosystem](https://github.com/wlejon/bro/blob/main/docs/ecosystem.md), though bro itself does not use it.

It is two things:

- **A worked example of a language on brass.** A front end lowers Lua to brass MIR and gets brass's interpreter, baseline JIT, background optimising JIT with OSR, AOT object emission, moving GC and fibers without writing any of them. Read `src/codegen/` and `src/runtime/` to see how.
- **A second front end for brass's optimiser.** Lua's code shapes differ from bronze's JavaScript, so benchmarking and diffing it against `lua5.4` and LuaJIT finds optimiser and GC problems JavaScript alone does not.

## Quick start

```bash
brasslua -e "print('hello from Lua 5.4')"
brasslua script.lua arg1 arg2
brasslua --tier=auto script.lua
brasslua --emit-obj script.o script.lua
```

From C++20:

```cpp
#include "brasslua/runtime.h"

auto res = brasslua::evalLuaSource("return 6 * 7");
// res.success == true, res.return_value.asInt64() == 42
```

An embedder can expose its own objects to Lua through `RuntimeState::setHostBridge` (`HostBridge` in `runtime.h`): globals Lua does not define, and property reads, writes and calls on objects the host marks as its own.

## Capabilities

- **Tiered JIT & AOT on brass:** `--tier=interp` (fast interpreter), `--tier=baseline` (baseline JIT), and `--tier=auto` (background optimizing JIT + OSR), plus native object emission (`--emit-obj` / `compileLuaToObjectFile`, `-O0`, `--dump-mir`).
- **NaN-boxed `Value`:** 64-bit NaN-boxing whose GC reference tags (`0xFFF1`, `0xFFF2`, `0xFFF8`, `0xFFFB`) are bronze's, with Lua 5.4's distinct float and 64-bit integer subtypes (48-bit inline `Int47` + heap-boxed `BoxedInt64`).
- **On `brass::gc::Heap`:** tables, strings, closures, upvalues, coroutines, userdata and boxed ints all allocate on a brass heap the runtime owns.
- **Lua 5.4 standard library:** core globals (`pcall`/`xpcall`, metatables, `pairs`/`ipairs`, `load`, `dofile`, `collectgarbage`), `coroutine` (over `brass::gc::Fiber`), `math`, `bit`, `string` (patterns + `pack`/`unpack`), `table`, `io`, and `os`.

## Building & Testing

Requires CMake ≥ 3.24, Ninja, and a C++20 compiler. `brass` resolves from a sibling checkout `../brass` or fetches `main` at configure via `cmake/bro_deps.cmake`.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

- `BRASSLUA_BUILD_TESTS` (default `ON` when top-level): builds `brasslua_tests` (CTest `brasslua_unit_and_oracle_tests`) and `brasslua_fuzz_tests` (CTest `brasslua_diff_fuzz_tests`).
- Differential oracle tests (`test_luajit_oracle`) and fuzz tests (`test_diff_fuzz`) compare output against `lua5.4` and `luajit` when found on `PATH` (skipped otherwise).
- Benchmarks: `bash benchmarks/run_benchmarks.sh [path/to/brasslua]` compares 16 workloads against `luajit` and `lua5.4`.

## CLI

```
brasslua [options] [script.lua [args...]]
  -e <code>               evaluate an inline Lua chunk (repeatable)
  --tier=interp|baseline|auto   select execution tier (default: auto)
  --emit-obj <path>       compile script to a native object file
  -O0                     disable optimization passes for --emit-obj
  --dump-mir              print lowered Brass MIR
  -v, --version           print version
```

## Layout

| Path | What |
|---|---|
| `include/brasslua/` | Public headers: `runtime.h`, `value.h`, `lua_table.h`, `ast.h`, `abi.h` |
| `src/lex/`, `src/parse/`, `src/sema/` | Lexer, parser, symbol resolution, and type/shape inference |
| `src/codegen/` | Brass MIR lowering (`mir_lowering*.cpp`) and tiered JIT/AOT runner (`jit_runner.cpp`) |
| `src/runtime/` | GC heap integration, ABI ops, pattern engine, and Lua 5.4 standard library |
| `src/cli/` | Standalone `brasslua` CLI (`main.cpp`) |
| `tests/`, `benchmarks/` | Unit and Lua 5.4/LuaJIT oracle tests, and the benchmark runner |

## License

MIT
