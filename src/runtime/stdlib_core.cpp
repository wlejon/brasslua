#include "runtime/runtime_internal.h"
#include "runtime/stdlib_aux.h"

#include <brass/gc/fiber.hpp>
#include <brass/gc/heap.hpp>
#include <brass/gc/tracer.hpp>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace brasslua {

namespace {

// A coroutine's state off the GC heap: the brass fiber it runs on (its own
// machine stack, which brass's collector walks while it is suspended), the
// values a resume or yield hands across, and how it ended. The coroutine
// object (a GC object, which may move) is reached through `self`, traced, so
// code on either side of a switch reads it fresh after the switch rather
// than through a pointer taken before it.
struct CoroutineContext {
    // A Lua call is a native frame here, so a coroutine's recursion depth is
    // its stack's; reserved, not committed, until used.
    static constexpr size_t kStackBytes = 1024 * 1024;
    std::unique_ptr<brass::gc::Fiber> fiber;
    Value self = Value::nil();
    std::vector<uint64_t> transfer_vals;
    std::string error_msg;
    Value error_val = Value::nil();
    bool has_error_val = false;
    bool error_occurred = false;
    // Set by coroutine.close: the suspended yield the coroutine resumes in
    // throws CoroutineUnwind instead of returning.
    bool closing = false;
    // This coroutine's pending <close> values (getCloseStack while it runs).
    // Each coroutine has its own: with one stack for the runtime, a block
    // ending on the resumer closed what a suspended coroutine had pushed
    // above it, and an abandoned coroutine's values stayed rooted for good.
    std::vector<uint64_t> close_stack;

    LuaCoroutine* coroutine() const noexcept { return static_cast<LuaCoroutine*>(self.asPointer()); }
};

// What coroutine.close throws at a suspended coroutine's yield to unwind its
// frames. Not a Lua error and not a std::exception, so no pcall on the
// coroutine's stack catches it; the coroutine's entry does.
struct CoroutineUnwind {};

void traceCoroutineContext(void* ctx_ptr, void* tracer_ptr) {
    auto* ctx = static_cast<CoroutineContext*>(ctx_ptr);
    auto& t = *static_cast<brass::gc::Tracer*>(tracer_ptr);
    for (uint64_t& tv : ctx->transfer_vals) {
        t.visit(&tv);
    }
    t.visit(reinterpret_cast<uint64_t*>(&ctx->self));
    t.visit(reinterpret_cast<uint64_t*>(&ctx->error_val));
    for (uint64_t& cv : ctx->close_stack) {
        t.visit(&cv);
    }
}

// The fiber's entry: the coroutine's body, with everything it can throw
// caught here, its outermost frame.
void coroutineEntry(void* arg) {
    auto* ctx = static_cast<CoroutineContext*>(arg);
    auto& rt = RuntimeState::current();
    const size_t close_mark = getCloseStack(rt).size();
    auto closeOnError = [&](uint64_t err_bits) -> uint64_t {
        try {
            closeStackTo(rt, close_mark, err_bits);
            return err_bits;
        } catch (const LuaRuntimeError& ce) {
            ctx->error_msg = ce.what();
            ctx->error_val = ce.error_value;
            ctx->has_error_val = ce.has_error_value;
            return ce.has_error_value ? ce.error_value.rawBits() : rt.makeStringValue(ce.what());
        } catch (const std::exception& ce) {
            ctx->error_msg = ce.what();
            ctx->error_val = Value::nil();
            ctx->has_error_val = false;
            return rt.makeStringValue(ce.what());
        }
    };
    try {
        uint64_t stack_args[8];
        RuntimeState::RootedValues heap_args(rt);
        size_t n = ctx->transfer_vals.size();
        uint64_t* init_ptr = stack_args;
        if (n > 8) {
            heap_args.values.assign(ctx->transfer_vals.begin(), ctx->transfer_vals.end());
            init_ptr = heap_args.values.data();
        } else {
            for (size_t i = 0; i < n; ++i) stack_args[i] = ctx->transfer_vals[i];
        }
        ctx->transfer_vals.clear();
        (void)brasslua_rt_call(
            Value::fromFunction(ctx->coroutine()->entry_closure).rawBits(),
            init_ptr,
            static_cast<int64_t>(n));
        size_t rcount = rt.multiRetCount();
        ctx->transfer_vals.resize(rcount);
        for (size_t i = 0; i < rcount; ++i) {
            ctx->transfer_vals[i] = rt.getMultiRet(i);
        }
    } catch (const CoroutineUnwind&) {
        ctx->transfer_vals.clear();
        try {
            closeStackTo(rt, close_mark, kNilBits);
        } catch (const LuaRuntimeError& e) {
            ctx->error_occurred = true;
            ctx->error_msg = e.what();
            ctx->error_val = e.error_value;
            ctx->has_error_val = e.has_error_value;
        } catch (const std::exception& e) {
            ctx->error_occurred = true;
            ctx->error_msg = e.what();
            ctx->has_error_val = false;
        }
    } catch (const LuaRuntimeError& e) {
        ctx->error_occurred = true;
        ctx->error_msg = e.what();
        ctx->error_val = e.error_value;
        ctx->has_error_val = e.has_error_value;
        uint64_t eb = e.has_error_value ? e.error_value.rawBits() : rt.makeStringValue(e.what());
        (void)closeOnError(eb);
    } catch (const std::exception& e) {
        ctx->error_occurred = true;
        ctx->error_msg = e.what();
        ctx->has_error_val = false;
        (void)closeOnError(rt.makeStringValue(e.what()));
    } catch (...) {
        ctx->error_occurred = true;
        ctx->error_msg = "unknown error in coroutine";
        ctx->has_error_val = false;
        (void)closeOnError(rt.makeStringValue(ctx->error_msg));
    }
    ctx->coroutine()->status = CoroutineStatus::Dead;
}

} // namespace

std::vector<uint64_t>* coroutineCloseStack(LuaCoroutine* co) noexcept {
    return co && co->ctx_state ? &static_cast<CoroutineContext*>(co->ctx_state)->close_stack : nullptr;
}

namespace {

CoroutineContext* contextOf(RuntimeState& rt, LuaCoroutine* co) {
    if (!co->ctx_state) {
        auto* ctx = new CoroutineContext();
        co->ctx_state = ctx;
        co->trace_ctx = &traceCoroutineContext;
        rt.heap().add_finalizer(
            reinterpret_cast<uintptr_t>(co),
            [](void* p) { delete static_cast<CoroutineContext*>(p); },
            ctx);
    }
    return static_cast<CoroutineContext*>(co->ctx_state);
}

// Runs `co` on its fiber until it yields, returns, errs or (closing) unwinds;
// `vals` go across as the resume's arguments. Returns with the coroutine's
// status and the running coroutine set back for the resumer.
void runCoroutine(RuntimeState& rt, Value co_val, CoroutineContext* ctx, const uint64_t* vals, size_t nvals) {
    auto* co = static_cast<LuaCoroutine*>(co_val.asPointer());
    ctx->self = co_val;
    if (!ctx->fiber) {
        ctx->fiber = brass::gc::Fiber::create(&coroutineEntry, ctx, CoroutineContext::kStackBytes);
        if (!ctx->fiber) throw LuaRuntimeError("cannot create a coroutine stack");
    }
    if (vals && nvals > 0) {
        ctx->transfer_vals.assign(vals, vals + nvals);
    } else {
        ctx->transfer_vals.clear();
    }

    LuaCoroutine* prev = getRunningCoroutine(rt);
    if (prev) prev->status = CoroutineStatus::Normal;
    co->caller = prev;
    co->status = CoroutineStatus::Running;
    setRunningCoroutine(rt, co);

    ctx->fiber->resume();

    // Both objects may have moved while the coroutine ran: read them again
    // through the traced references.
    co = ctx->coroutine();
    prev = co->caller;
    co->caller = nullptr;
    setRunningCoroutine(rt, prev);
    if (prev) prev->status = CoroutineStatus::Running;
    if (ctx->fiber->finished()) {
        co->status = CoroutineStatus::Dead;
        ctx->fiber.reset();
    }
}

uint64_t luaPrint(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    std::string out;
    for (int64_t i = 0; i < nargs; ++i) {
        if (i > 0) out.push_back('\t');
        out.append(valueToStdString(rt, Value(args[i])));
    }
    out.push_back('\n');
    rt.writeOutput(out);
    rt.setMultiRet(nullptr, 0);
    return kNilBits;
}

uint64_t luaType(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1) {
        throw LuaRuntimeError("bad argument #1 to 'type' (value expected)");
    }
    Value v(args[0]);
    if (v.isNil()) return rt.makeStringValue("nil");
    if (v.isBool()) return rt.makeStringValue("boolean");
    if (v.isNumeric()) return rt.makeStringValue("number");
    if (v.isString()) return rt.makeStringValue("string");
    if (v.isTable()) return rt.makeStringValue("table");
    if (v.isFunction()) return rt.makeStringValue("function");
    if (v.isCoroutine()) return rt.makeStringValue("thread");
    if (v.isUserdata()) return rt.makeStringValue("userdata");
    return rt.makeStringValue("nil");
}

uint64_t luaToString(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1) {
        throw LuaRuntimeError("bad argument #1 to 'tostring' (value expected)");
    }
    Value v(args[0]);
    if (v.isString()) return v.rawBits();
    return rt.makeStringValue(valueToStdString(rt, v));
}

uint64_t luaToNumber(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    Args a(args, nargs, "tonumber");
    if (a.isNoneOrNil(2)) {
        Value v = a.at(1);
        if (v.isNumeric()) return v.rawBits();
        if (v.isString()) {
            auto* s = static_cast<const LuaString*>(v.asPointer());
            Value n;
            if (stringToNumber(std::string_view(s->data, s->length), n)) return n.rawBits();
        }
        a.checkAny(1);
        return kNilBits;
    }
    int64_t base = a.checkInteger(2);
    if (!a.at(1).isString()) a.typeError(1, "string");
    if (base < 2 || base > 36) a.error(2, "base out of range");
    auto* s = static_cast<const LuaString*>(a.at(1).asPointer());
    int64_t n = 0;
    if (stringToIntegerInBase(std::string_view(s->data, s->length), static_cast<int>(base), n)) {
        return Value::fromInt64(n).rawBits();
    }
    return kNilBits;
}

uint64_t luaAssert(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    Value cond = nargs > 0 ? Value(args[0]) : Value::nil();
    if (!cond.isTruthy()) {
        if (nargs >= 2) {
            Value err_val(args[1]);
            std::string msg = err_val.isNil() ? "assertion failed!" : valueToStdString(rt, err_val);
            throw LuaRuntimeError(msg, err_val);
        }
        throw LuaRuntimeError("assertion failed!");
    }
    std::vector<uint64_t> ret(args, args + nargs);
    return returnMulti(rt, ret);
}

uint64_t luaError(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    Value err_val = nargs > 0 ? Value(args[0]) : Value::nil();
    throw LuaRuntimeError(valueToStdString(rt, err_val), err_val);
}

uint64_t closeAfterError(RuntimeState& rt, size_t close_mark, uint64_t err_bits) {
    try {
        closeStackTo(rt, close_mark, err_bits);
        return err_bits;
    } catch (const LuaRuntimeError& ce) {
        return ce.has_error_value ? ce.error_value.rawBits() : rt.makeStringValue(ce.what());
    } catch (const std::exception& ce) {
        return rt.makeStringValue(ce.what());
    }
}

uint64_t luaPcall(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1) {
        return returnMulti(rt, {Value::fromBool(false).rawBits(), rt.makeStringValue("value expected")});
    }
    const size_t close_mark = getCloseStack(rt).size();
    try {
        (void)brasslua_rt_call(args[0], nargs > 1 ? args + 1 : nullptr, nargs - 1);
        std::vector<uint64_t> ret;
        size_t mcount = rt.multiRetCount();
        ret.reserve(mcount + 1);
        ret.push_back(Value::fromBool(true).rawBits());
        for (size_t i = 0; i < mcount; ++i) {
            ret.push_back(rt.getMultiRet(i));
        }
        return returnMulti(rt, ret);
    } catch (const LuaRuntimeError& e) {
        uint64_t err_bits = e.has_error_value ? e.error_value.rawBits() : rt.makeStringValue(e.what());
        err_bits = closeAfterError(rt, close_mark, err_bits);
        return returnMulti(rt, {Value::fromBool(false).rawBits(), err_bits});
    } catch (const std::exception& e) {
        uint64_t err_bits = closeAfterError(rt, close_mark, rt.makeStringValue(e.what()));
        return returnMulti(rt, {Value::fromBool(false).rawBits(), err_bits});
    }
}

uint64_t luaXpcall(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 2) {
        return returnMulti(rt, {Value::fromBool(false).rawBits(), rt.makeStringValue("value expected")});
    }
    uint64_t fn = args[0];
    uint64_t msgh = args[1];
    const size_t close_mark = getCloseStack(rt).size();
    auto runHandler = [&](uint64_t err_bits) -> uint64_t {
        err_bits = closeAfterError(rt, close_mark, err_bits);
        try {
            uint64_t handled = brasslua_rt_call_1(msgh, err_bits);
            return returnMulti(rt, {Value::fromBool(false).rawBits(), handled});
        } catch (const CoroutineUnwind&) {
            throw;
        } catch (...) {
            return returnMulti(rt, {Value::fromBool(false).rawBits(), rt.makeStringValue("error in error handling")});
        }
    };
    try {
        (void)brasslua_rt_call(fn, nargs > 2 ? args + 2 : nullptr, nargs - 2);
        std::vector<uint64_t> ret;
        size_t mcount = rt.multiRetCount();
        ret.reserve(mcount + 1);
        ret.push_back(Value::fromBool(true).rawBits());
        for (size_t i = 0; i < mcount; ++i) {
            ret.push_back(rt.getMultiRet(i));
        }
        return returnMulti(rt, ret);
    } catch (const LuaRuntimeError& e) {
        uint64_t err_bits = e.has_error_value ? e.error_value.rawBits() : rt.makeStringValue(e.what());
        return runHandler(err_bits);
    } catch (const std::exception& e) {
        return runHandler(rt.makeStringValue(e.what()));
    }
}

uint64_t luaSelect(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    // luaB_select.
    auto& rt = RuntimeState::current();
    const Args a(args, nargs, "select");
    const Value first = a.at(1);
    if (first.isString()) {
        const std::string_view s = valueToStringView(rt, first);
        if (!s.empty() && s[0] == '#') return Value::fromInt64(nargs - 1).rawBits();
    }
    int64_t i = a.checkInteger(1);
    if (i < 0) {
        i = nargs + i;
    } else if (i > nargs) {
        i = nargs;
    }
    if (i < 1) a.error(1, "index out of range");
    return returnValues(rt, args + i, static_cast<size_t>(nargs - i));
}

uint64_t luaRawget(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    Args a(args, nargs, "rawget");
    if (!a.at(1).isTable()) a.typeError(1, "table");
    a.checkAny(2);
    return brasslua_rt_rawget(args[0], args[1]);
}

uint64_t luaRawset(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    Args a(args, nargs, "rawset");
    if (!a.at(1).isTable()) a.typeError(1, "table");
    a.checkAny(2);
    a.checkAny(3);
    return brasslua_rt_rawset(args[0], args[1], args[2]);
}

uint64_t luaRawequal(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 2) return Value::fromBool(false).rawBits();
    Value a(args[0]), b(args[1]);
    if (a.isNumeric() && b.isNumeric()) {
        if (a.isInteger() && b.isInteger()) {
            return Value::fromBool(a.asInt64() == b.asInt64()).rawBits();
        }
        if (a.isFloat() && b.isFloat()) {
            return Value::fromBool(a.asDouble() == b.asDouble()).rawBits();
        }
        return Value::fromBool(brasslua_rt_eq(args[0], args[1]) != 0).rawBits();
    }
    if (a.isString() && b.isString()) {
        // No metamethod applies to strings: equality is their bytes.
        return Value::fromBool(brasslua_rt_eq(args[0], args[1]) != 0).rawBits();
    }
    return Value::fromBool(a == b).rawBits();
}

uint64_t luaRawlen(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1) return Value::fromInt64(0).rawBits();
    Value v(args[0]);
    if (v.isString()) {
        auto* s = static_cast<const LuaString*>(v.asPointer());
        return Value::fromInt64(s ? static_cast<int64_t>(s->length) : 0).rawBits();
    }
    if (v.isTable()) {
        return Value::fromInt64(rawTableLength(static_cast<LuaTable*>(v.asPointer()))).rawBits();
    }
    throw LuaRuntimeError("bad argument #1 to 'rawlen' (table or string expected)");
}

uint64_t luaGetmetatable(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1) return kNilBits;
    auto& rt = RuntimeState::current();
    Value v(args[0]);
    LuaTable* mt = nullptr;
    if (v.isTable()) {
        auto* tbl = static_cast<LuaTable*>(v.asPointer());
        if (tbl) mt = tbl->metatable;
    } else if (v.isFullUserdata()) {
        auto* ud = static_cast<LuaUserdata*>(v.asPointer());
        if (ud) mt = ud->metatable;
    } else if (v.isString()) {
        mt = getStringMetatable(rt);
    }
    if (!mt) return kNilBits;
    uint32_t mt_flags = getOrComputeMetatableFlags(rt, mt);
    if ((mt_flags & kMetaProtected) != 0) {
        uint32_t mm_id = rt.internString("__metatable");
        uint64_t protected_mt = brasslua_rt_rawget(
            Value::fromTable(mt).rawBits(),
            Value::fromString(rt.getLuaStringById(mm_id)).rawBits());
        if (!Value(protected_mt).isNil()) {
            return protected_mt;
        }
    }
    return Value::fromTable(mt).rawBits();
}

uint64_t luaSetmetatable(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 2 || !Value(args[0]).isTable()) {
        throw LuaRuntimeError("bad argument #1 to 'setmetatable' (table expected)");
    }
    auto& rt = RuntimeState::current();
    auto* tbl = static_cast<LuaTable*>(Value(args[0]).asPointer());
    if (tbl->metatable) {
        uint32_t old_flags = getOrComputeMetatableFlags(rt, tbl->metatable);
        if ((old_flags & kMetaProtected) != 0) {
            throw LuaRuntimeError("cannot change a protected metatable");
        }
    }
    Value mt_val(args[1]);
    if (mt_val.isNil()) {
        tbl->metatable = nullptr;
        tbl->flags = 0;
    } else if (mt_val.isTable()) {
        auto* mt = static_cast<LuaTable*>(mt_val.asPointer());
        tbl->metatable = mt;
        uint32_t mt_flags = getOrComputeMetatableFlags(rt, mt);
        tbl->flags = (tbl->flags & kMetaGcArmed) | kMetaHasMetatable | (mt_flags & kMetaTableFlagsMask);
        if ((mt_flags & kMetaGc) != 0) {
            armTableFinalizerIfNeeded(rt, tbl);
        }
        rt.heap().write_barrier(reinterpret_cast<uintptr_t>(tbl), args[1]);
    } else {
        throw LuaRuntimeError("bad argument #2 to 'setmetatable' (nil or table expected)");
    }
    return args[0];
}

uint64_t luaNext(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    Args a(args, nargs, "next");
    if (!a.at(1).isTable()) a.typeError(1, "table");
    uint64_t key = nargs >= 2 ? args[1] : kNilBits;
    uint64_t val = kNilBits;
    uint64_t next_key = brasslua_rt_next(args[0], key, &val);
    if (Value(next_key).isNil()) {
        return returnMulti(rt, {kNilBits});
    }
    return returnMulti(rt, {next_key, val});
}

uint64_t luaPairs(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1) return kNilBits;
    Value t(args[0]);
    Value mm = lookupMetamethod(rt, t, "__pairs");
    if (!mm.isNil()) {
        return brasslua_rt_call_1(mm.rawBits(), args[0]);
    }
    Value next_fn = rt.getGlobal("next");
    return returnMulti(rt, {next_fn.rawBits(), args[0], kNilBits});
}

uint64_t luaIpairsIter(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 2) return kNilBits;
    int64_t idx = static_cast<int64_t>(static_cast<uint64_t>(Value(args[1]).asInt64()) + 1ULL);
    uint64_t v = brasslua_rt_table_get_int(args[0], idx);
    if (Value(v).isNil()) {
        return returnMulti(rt, {kNilBits});
    }
    return returnMulti(rt, {Value::fromInt64(idx).rawBits(), v});
}

uint64_t luaIpairs(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1) return kNilBits;
    Value iter_fn = makeNativeMultiClosure(rt, &luaIpairsIter, 2);
    return returnMulti(rt, {iter_fn.rawBits(), args[0], Value::fromInt64(0).rawBits()});
}

uint64_t luaCollectgarbage(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    std::string_view opt = (nargs >= 1 && Value(args[0]).isString())
                               ? valueToStringView(rt, Value(args[0]))
                               : "collect";
    if (opt == "count") {
        double kb = static_cast<double>(rt.heap().young_used_bytes() + rt.heap().old_used_bytes()) / 1024.0;
        return Value::fromDouble(kb).rawBits();
    }
    if (opt == "isrunning") {
        return Value::fromBool(true).rawBits();
    }
    if (opt == "collect" || opt == "step") {
        rt.collectGarbage();
        return Value::fromBool(true).rawBits();
    }
    return Value::fromInt64(0).rawBits();
}

// luaB_load: a string chunk (a number is one too) named by itself unless
// named, or the pieces a reader function returns until nil or "", named
// "=(load)". Compiled once, to the chunk's main function; a chunk that does
// not compile gives nil and the message.
uint64_t luaLoad(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    const Args a(args, nargs, "load");
    const Value chunk = a.at(1);
    std::string code;
    std::string name;
    char numbuf[kNumberBufSize];
    if (chunk.isString() || chunk.isNumeric()) {
        code = std::string(a.checkString(1, numbuf));
        name = std::string(a.optString(2, numbuf, code));
    } else {
        if (!chunk.isFunction()) a.typeError(1, "function");
        name = std::string(a.optString(2, numbuf, "=(load)"));
        for (;;) {
            const Value piece(brasslua_rt_call_0(chunk.rawBits()));
            if (piece.isNil()) break;
            if (!piece.isString()) {
                return returnMulti(rt, {kNilBits, rt.makeStringValue("reader function must return a string")});
            }
            std::string_view sv = valueToStringView(rt, piece);
            if (sv.empty()) break;
            code.append(sv);
        }
    }
    LuaNativeFn entry = nullptr;
    try {
        ExecutionOptions opts;
        opts.source_name = name;
        entry = compileLuaChunk(code, opts);
    } catch (const std::exception& e) {
        return returnMulti(rt, {kNilBits, rt.makeStringValue(e.what())});
    }
    uint64_t fn_bits = Value::fromFunction(rt.allocClosure(entry, nullptr, 0, 0)).rawBits();
    return returnMulti(rt, {fn_bits});
}

uint64_t luaDofile(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs < 1 || !Value(args[0]).isString()) {
        throw LuaRuntimeError("bad argument #1 to 'dofile' (string expected)");
    }
    std::string path(valueToStringView(rt, Value(args[0])));
    ExecutionResult res = evalLuaFile(path);
    if (!res.success) {
        throw LuaRuntimeError(res.error_message);
    }
    if (!res.return_values.empty()) {
        std::vector<uint64_t> rbits;
        rbits.reserve(res.return_values.size());
        for (const Value& v : res.return_values) rbits.push_back(v.rawBits());
        return returnMulti(rt, rbits);
    }
    rt.setMultiRet(nullptr, 0);
    return res.return_value.rawBits();
}

// ---- Coroutine Library ----

// auxresume's refusal of a coroutine that is not suspended.
const char* resumeRefusal(const LuaCoroutine* co) noexcept {
    return co->status == CoroutineStatus::Dead ? "cannot resume dead coroutine"
                                               : "cannot resume non-suspended coroutine";
}

uint64_t luaCoroCreate(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1 || !Value(args[0]).isFunction()) {
        throw LuaRuntimeError("bad argument #1 to 'coroutine.create' (function expected)");
    }
    auto& rt = RuntimeState::current();
    auto* entry = static_cast<LuaClosure*>(Value(args[0]).asPointer());
    LuaCoroutine* co = rt.allocCoroutine(entry);
    return Value::fromCoroutine(co).rawBits();
}

uint64_t luaCoroStatus(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1 || !Value(args[0]).isCoroutine()) {
        throw LuaRuntimeError("bad argument #1 to 'coroutine.status' (thread expected)");
    }
    auto& rt = RuntimeState::current();
    auto* co = static_cast<LuaCoroutine*>(Value(args[0]).asPointer());
    if (co == getMainThread(rt) && getRunningCoroutine(rt)) return rt.makeStringValue("normal");
    switch (co->status) {
        case CoroutineStatus::Suspended: return rt.makeStringValue("suspended");
        case CoroutineStatus::Running:   return rt.makeStringValue("running");
        case CoroutineStatus::Normal:    return rt.makeStringValue("normal");
        case CoroutineStatus::Dead:      return rt.makeStringValue("dead");
    }
    return rt.makeStringValue("dead");
}

uint64_t luaCoroRunning(void* /*cl*/, const uint64_t* /*args*/, int64_t /*nargs*/) {
    auto& rt = RuntimeState::current();
    LuaCoroutine* running = getRunningCoroutine(rt);
    if (!running) {
        return returnMulti(rt, {Value::fromCoroutine(getMainThread(rt)).rawBits(), Value::fromBool(true).rawBits()});
    }
    return returnMulti(rt, {Value::fromCoroutine(running).rawBits(), Value::fromBool(false).rawBits()});
}

uint64_t luaCoroIsYieldable(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    if (nargs >= 1 && Value(args[0]).isCoroutine()) {
        auto* co = static_cast<LuaCoroutine*>(Value(args[0]).asPointer());
        if (co == getMainThread(rt)) return Value::fromBool(false).rawBits();
        return Value::fromBool(co != nullptr && co->status != CoroutineStatus::Dead).rawBits();
    }
    return Value::fromBool(getRunningCoroutine(rt) != nullptr).rawBits();
}

uint64_t luaCoroResume(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1 || !Value(args[0]).isCoroutine()) {
        throw LuaRuntimeError("bad argument #1 to 'coroutine.resume' (thread expected)");
    }
    auto& rt = RuntimeState::current();
    auto* co = static_cast<LuaCoroutine*>(Value(args[0]).asPointer());
    if (co->status != CoroutineStatus::Suspended) {
        return returnMulti(rt, {Value::fromBool(false).rawBits(), rt.makeStringValue(resumeRefusal(co))});
    }

    CoroutineContext* ctx = contextOf(rt, co);
    runCoroutine(rt, Value(args[0]), ctx, nargs > 1 ? (args + 1) : nullptr,
                 nargs > 1 ? static_cast<size_t>(nargs - 1) : 0);

    if (ctx->error_occurred) {
        ctx->error_occurred = false;
        uint64_t err_bits = ctx->has_error_val ? ctx->error_val.rawBits() : rt.makeStringValue(ctx->error_msg);
        ctx->error_val = Value::nil();
        ctx->has_error_val = false;
        return returnMulti(rt, {Value::fromBool(false).rawBits(), err_bits});
    }
    size_t tsize = ctx->transfer_vals.size();
    if (tsize <= 7) {
        uint64_t stack_ret[8];
        stack_ret[0] = Value::fromBool(true).rawBits();
        for (size_t i = 0; i < tsize; ++i) {
            stack_ret[i + 1] = ctx->transfer_vals[i];
        }
        ctx->transfer_vals.clear();
        rt.setMultiRet(stack_ret, tsize + 1);
        return stack_ret[0];
    }
    std::vector<uint64_t> ret;
    ret.reserve(tsize + 1);
    ret.push_back(Value::fromBool(true).rawBits());
    ret.insert(ret.end(), ctx->transfer_vals.begin(), ctx->transfer_vals.end());
    ctx->transfer_vals.clear();
    return returnMulti(rt, ret);
}

uint64_t luaCoroYield(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    LuaCoroutine* co = getRunningCoroutine(rt);
    if (!co || !co->ctx_state || brass::gc::Fiber::current() == nullptr) {
        throw LuaRuntimeError("attempt to yield from outside a coroutine");
    }
    auto* ctx = static_cast<CoroutineContext*>(co->ctx_state);
    if (args && nargs > 0) {
        ctx->transfer_vals.assign(args, args + nargs);
    } else {
        ctx->transfer_vals.clear();
    }
    co->status = CoroutineStatus::Suspended;
    brass::gc::Fiber::suspend();
    if (ctx->closing) throw CoroutineUnwind{};
    size_t rsize = ctx->transfer_vals.size();
    uint64_t r0 = rsize > 0 ? ctx->transfer_vals[0] : kNilBits;
    rt.setMultiRet(ctx->transfer_vals.data(), rsize);
    ctx->transfer_vals.clear();
    return r0;
}

uint64_t luaCoroWrapCaller(void* cl_ptr, const uint64_t* args, int64_t nargs) {
    auto& rt = RuntimeState::current();
    auto* cl = static_cast<LuaClosure*>(cl_ptr);
    if (!cl || cl->upvalue_count < 1 || !cl->upvalues[0]) return kNilBits;
    uint64_t co_bits = cl->upvalues[0]->value;
    if (!Value(co_bits).isCoroutine()) {
        throw LuaRuntimeError("bad argument #1 to 'coroutine.resume' (thread expected)");
    }
    auto* co = static_cast<LuaCoroutine*>(Value(co_bits).asPointer());
    if (co->status != CoroutineStatus::Suspended) {
        throw LuaRuntimeError(resumeRefusal(co));
    }
    CoroutineContext* ctx = contextOf(rt, co);
    runCoroutine(rt, Value(co_bits), ctx, args, nargs > 0 ? static_cast<size_t>(nargs) : 0);
    if (ctx->error_occurred) {
        ctx->error_occurred = false;
        Value ev = ctx->error_val;
        bool had = ctx->has_error_val;
        ctx->error_val = Value::nil();
        ctx->has_error_val = false;
        if (had) {
            throw LuaRuntimeError(valueToStdString(rt, ev), ev);
        }
        throw LuaRuntimeError(ctx->error_msg);
    }
    size_t tsize = ctx->transfer_vals.size();
    uint64_t r0 = tsize > 0 ? ctx->transfer_vals[0] : kNilBits;
    rt.setMultiRet(ctx->transfer_vals.data(), tsize);
    ctx->transfer_vals.clear();
    return r0;
}

uint64_t luaCoroWrap(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    uint64_t co_bits = luaCoroCreate(nullptr, args, nargs);
    auto& rt = RuntimeState::current();
    LuaClosure* wrapper = rt.allocClosure(&luaCoroWrapCaller, nullptr, 1, 0);
    wrapper->upvalues[0]->value = co_bits;
    return Value::fromFunction(wrapper).rawBits();
}

uint64_t luaCoroClose(void* /*cl*/, const uint64_t* args, int64_t nargs) {
    if (nargs < 1 || !Value(args[0]).isCoroutine()) {
        throw LuaRuntimeError("bad argument #1 to 'coroutine.close' (thread expected)");
    }
    auto& rt = RuntimeState::current();
    auto* co = static_cast<LuaCoroutine*>(Value(args[0]).asPointer());
    if (co->status == CoroutineStatus::Running || co->status == CoroutineStatus::Normal) {
        throw LuaRuntimeError("cannot close a running or normal coroutine");
    }
    // A coroutine suspended mid-body is resumed once more, to unwind: its
    // yield throws CoroutineUnwind, which runs the C++ frames' destructors on
    // the way out and ends at the entry; then its stack is freed.
    auto* ctx = static_cast<CoroutineContext*>(co->ctx_state);
    if (ctx && ctx->fiber && ctx->fiber->started() && co->status == CoroutineStatus::Suspended) {
        ctx->closing = true;
        runCoroutine(rt, Value(args[0]), ctx, nullptr, 0);
        ctx->closing = false;
        co = ctx->coroutine();
    }
    co->status = CoroutineStatus::Dead;
    if (ctx) {
        ctx->fiber.reset();
        ctx->transfer_vals.clear();
        if (ctx->error_occurred) {
            ctx->error_occurred = false;
            uint64_t err_bits =
                ctx->has_error_val ? ctx->error_val.rawBits() : rt.makeStringValue(ctx->error_msg);
            ctx->error_val = Value::nil();
            ctx->has_error_val = false;
            return returnMulti(rt, {Value::fromBool(false).rawBits(), err_bits});
        }
    }
    uint64_t ok_bits = Value::fromBool(true).rawBits();
    return returnMulti(rt, {ok_bits});
}

} // namespace

void registerCoreStdlib(RuntimeState& rt) {
    rt.setGlobal("print", makeNativeMultiClosure(rt, &luaPrint));
    rt.setGlobal("type", makeNativeClosure(rt, &luaType, 1));
    rt.setGlobal("tostring", makeNativeClosure(rt, &luaToString, 1));
    rt.setGlobal("tonumber", makeNativeClosure(rt, &luaToNumber, 1));
    rt.setGlobal("assert", makeNativeMultiClosure(rt, &luaAssert, 1));
    rt.setGlobal("error", makeNativeClosure(rt, &luaError, 1));
    rt.setGlobal("pcall", makeNativeMultiClosure(rt, &luaPcall, 1));
    rt.setGlobal("xpcall", makeNativeMultiClosure(rt, &luaXpcall, 2));
    rt.setGlobal("select", makeNativeMultiClosure(rt, &luaSelect, 1));
    rt.setGlobal("rawget", makeNativeClosure(rt, &luaRawget, 2));
    rt.setGlobal("rawset", makeNativeClosure(rt, &luaRawset, 3));
    rt.setGlobal("rawequal", makeNativeClosure(rt, &luaRawequal, 2));
    rt.setGlobal("rawlen", makeNativeClosure(rt, &luaRawlen, 1));
    rt.setGlobal("getmetatable", makeNativeClosure(rt, &luaGetmetatable, 1));
    rt.setGlobal("setmetatable", makeNativeClosure(rt, &luaSetmetatable, 2));
    rt.setGlobal("next", makeNativeMultiClosure(rt, &luaNext, 2));
    rt.setGlobal("pairs", makeNativeMultiClosure(rt, &luaPairs, 1));
    rt.setGlobal("ipairs", makeNativeMultiClosure(rt, &luaIpairs, 1));
    rt.setGlobal("collectgarbage", makeNativeClosure(rt, &luaCollectgarbage, 1));
    rt.setGlobal("load", makeNativeMultiClosure(rt, &luaLoad, 1));
    rt.setGlobal("dofile", makeNativeMultiClosure(rt, &luaDofile, 1));
    rt.setGlobal("_VERSION", Value(rt.makeStringValue("Lua 5.4")));
    rt.setGlobal("_G", Value::fromTable(rt.envTable()));

    LuaTable* coro_tbl = rt.allocTable(0, 8);
    setTableFieldStr(rt, coro_tbl, "create", makeNativeClosure(rt, &luaCoroCreate, 1));
    setTableFieldStr(rt, coro_tbl, "resume", makeNativeMultiClosure(rt, &luaCoroResume, 1));
    setTableFieldStr(rt, coro_tbl, "yield", makeNativeMultiClosure(rt, &luaCoroYield, 0));
    setTableFieldStr(rt, coro_tbl, "wrap", makeNativeClosure(rt, &luaCoroWrap, 1));
    setTableFieldStr(rt, coro_tbl, "status", makeNativeClosure(rt, &luaCoroStatus, 1));
    setTableFieldStr(rt, coro_tbl, "running", makeNativeMultiClosure(rt, &luaCoroRunning, 0));
    setTableFieldStr(rt, coro_tbl, "isyieldable", makeNativeClosure(rt, &luaCoroIsYieldable, 0));
    setTableFieldStr(rt, coro_tbl, "close", makeNativeMultiClosure(rt, &luaCoroClose, 1));
    rt.setGlobal("coroutine", Value::fromTable(coro_tbl));
}

} // namespace brasslua
