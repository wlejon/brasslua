# brasslua

A Lua 5.4 JIT/AOT compiler and runtime built on [brass](https://github.com/wlejon/brass), with an optional `bronze::embed` bridge (`brasslua_bronze`) that shares a single `brass::gc::Heap` with JavaScript. Part of the [bro ecosystem](https://github.com/wlejon/bro/blob/main/docs/ecosystem.md).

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

When linked against `brasslua::bronze`, attach to the active Bronze realm so Lua and JS share one GC heap and global surface:

```cpp
#include "brasslua/bronze_bridge.h"

brasslua::bronze_bridge::attachBronzeBridge();
auto res = brasslua::bronze_bridge::evalLuaInBronzeRealm(
    "return Math:max(10, 42)");
```

## Capabilities

- **Tiered JIT & AOT on Brass:** supports `--tier=interp` (fast interpreter), `--tier=baseline` (baseline JIT), and `--tier=auto` (background optimizing JIT + OSR), plus native object emission (`--emit-obj` / `compileLuaToObjectFile`, `-O0`, `--dump-mir`).
- **Bronze-compatible NaN-boxed `Value`:** 64-bit NaN-boxing sharing `bronze::Value`'s GC reference tags (`0xFFF1`, `0xFFF2`, `0xFFF8`, `0xFFFB`), with Lua 5.4's distinct float and 64-bit integer subtypes (48-bit inline `Int47` + heap-boxed `BoxedInt64`).
- **One Heap Rule:** allocates tables, strings, closures, upvalues, coroutines, userdata, and boxed ints directly on `brass::gc::Heap` (attachable to an external heap via `RuntimeState::attachExternalHeap`).
- **Lua 5.4 standard library:** core globals (`pcall`/`xpcall`, metatables, `pairs`/`ipairs`, `load`, `dofile`, `collectgarbage`), `coroutine` (over `brass::gc::Fiber`), `math`, `bit`, `string` (patterns + `pack`/`unpack`), `table`, `io`, and `os`.
- **JavaScript bridge (`brasslua::bronze`):** exposes Bronze globals (`window`, `document`, `bro.*`, `Math`, `JSON`) plus `null`, `await`, and `totable`, handling UTF-8/binary strings (`Uint8Array`), 1-based/0-based tables/arrays, `Int64`/`BigInt`, cross-language exceptions, and Promise/coroutine `await`.

## Building & Testing

Requires CMake ≥ 3.24, Ninja, and a C++20 compiler. Dependencies (`brass` and optionally `bronze`) resolve from sibling checkouts `../brass` / `../bronze` or fetch `main` at configure via `cmake/bro_deps.cmake`.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Key CMake options and targets:

- `BRASSLUA_ENABLE_BRONZE` (default `ON` when top-level): builds `brasslua::bronze` and the `brasslua_bronze_tests` executable (registered in CTest as `brasslua_bronze_bridge_tests`).
- `BRASSLUA_BUILD_TESTS` (default `ON` when top-level): builds the `brasslua_tests` executable (registered in CTest as `brasslua_unit_and_oracle_tests`).
- Differential oracle tests (`test_luajit_oracle`) automatically compare output against `lua5.4` and `luajit` when found on `PATH` (skipped otherwise).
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
| `include/brasslua/` | Public headers: `runtime.h`, `value.h`, `lua_table.h`, `ast.h`, `abi.h`, `bronze_bridge.h` |
| `src/lex/`, `src/parse/`, `src/sema/` | Lexer, parser, symbol resolution, and type/shape inference |
| `src/codegen/` | Brass MIR lowering (`mir_lowering*.cpp`) and tiered JIT/AOT runner (`jit_runner.cpp`) |
| `src/runtime/` | GC heap integration, ABI ops, pattern engine, and Lua 5.4 standard library |
| `src/bronze/` | Shared-heap `HostBridge` and JS↔Lua value conversion (`bronze_bridge.cpp`) |
| `src/cli/` | Standalone `brasslua` CLI (`main.cpp`) |
| `tests/`, `benchmarks/` | Unit, Lua 5.4/LuaJIT oracle, Bronze bridge tests, and benchmark runner |

## License

MIT
