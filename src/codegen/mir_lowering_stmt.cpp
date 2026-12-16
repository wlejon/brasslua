#include "codegen/mir_lowering.h"

namespace brasslua {

using brass::BasicBlock;
using brass::Type;

bool MirModuleLowerer::stmtsHaveClose(const std::vector<StmtPtr>& stmts) noexcept {
    for (const auto& sp : stmts) {
        if (!sp) continue;
        bool found = std::visit(
            [](const auto& s) -> bool {
                using T = std::decay_t<decltype(s)>;
                if constexpr (std::is_same_v<T, LocalStmt>) {
                    for (const auto& v : s.vars) {
                        if (v.is_close) return true;
                    }
                    return false;
                } else if constexpr (std::is_same_v<T, BlockStmt>) {
                    return stmtsHaveClose(s.body);
                } else if constexpr (std::is_same_v<T, IfStmt>) {
                    for (const auto& br : s.branches) {
                        if (stmtsHaveClose(br.body)) return true;
                    }
                    return stmtsHaveClose(s.else_body);
                } else if constexpr (std::is_same_v<T, WhileStmt>) {
                    return stmtsHaveClose(s.body);
                } else if constexpr (std::is_same_v<T, RepeatStmt>) {
                    return stmtsHaveClose(s.body);
                } else if constexpr (std::is_same_v<T, NumericForStmt>) {
                    return stmtsHaveClose(s.body);
                } else if constexpr (std::is_same_v<T, GenericForStmt>) {
                    return s.iter_exprs.size() >= 4 ||
                           (!s.iter_exprs.empty() && isCallOrVararg(*s.iter_exprs.back())) ||
                           stmtsHaveClose(s.body);
                } else {
                    return false;
                }
            },
            sp->node);
        if (found) return true;
    }
    return false;
}

void MirModuleLowerer::lowerBlockStmts(FunctionBuildState& st, const std::vector<StmtPtr>& stmts) {
    // Pre-register any ::label:: targets in this block so forward `goto` works
    for (const auto& s : stmts) {
        if (const auto* lbl = std::get_if<LabelStmt>(&s->node)) {
            if (st.label_blocks.find(lbl->label) == st.label_blocks.end()) {
                st.label_blocks[lbl->label] = st.newBlock("lbl_" + lbl->label);
            }
        }
    }
    for (const auto& s : stmts) {
        if (st.isTerminated()) {
            break;
        }
        lowerStmt(st, *s);
    }
}

void MirModuleLowerer::lowerStmt(FunctionBuildState& st, const Stmt& stmt) {
    auto& b = st.builder;

    std::visit(
        [&](const auto& s) {
            using T = std::decay_t<decltype(s)>;

            if constexpr (std::is_same_v<T, LocalStmt>) {
                bool expand_last = !s.init.empty() && s.vars.size() > s.init.size() &&
                                   isCallOrVararg(*s.init.back());
                std::vector<MirValue> init_vals;
                init_vals.reserve(s.init.size());
                for (size_t i = 0; i < s.init.size(); ++i) {
                    const bool multi = expand_last && i + 1 == s.init.size();
                    init_vals.push_back(multi ? lowerMultiExpr(st, *s.init[i]) : lowerExpr(st, *s.init[i]));
                }

                for (size_t i = 0; i < s.vars.size(); ++i) {
                    const LocalAttr& vattr = s.vars[i];
                    Rep rep = (vattr.is_close || vattr.is_captured)
                                  ? Rep::Boxed
                                  : repForInferredType(vattr.inferred_type);
                    defineLocal(st, vattr.symbol_id, rep, vattr.is_captured, vattr.is_close);

                    MirValue rhs_mv;
                    if (i < init_vals.size()) {
                        if (expand_last && i + 1 == init_vals.size()) {
                            BValue* m0 = b.build_call("brasslua_rt_get_multiret", Type::i64(), {b.build_iconst_i64(0)});
                            rhs_mv = MirValue{m0, Rep::Boxed};
                        } else {
                            rhs_mv = init_vals[i];
                        }
                    } else if (expand_last) {
                        size_t m_idx = i - (init_vals.size() - 1);
                        BValue* mv = b.build_call("brasslua_rt_get_multiret", Type::i64(),
                                                 {b.build_iconst_i64(static_cast<int64_t>(m_idx))});
                        rhs_mv = MirValue{mv, Rep::Boxed};
                    } else {
                        rhs_mv = MirValue{b.build_iconst_i64(static_cast<int64_t>(kNilBits)), Rep::Boxed};
                    }
                    storeVar(st, vattr.symbol_id, vattr.name, 0, rhs_mv);
                    if (vattr.is_close) {
                        b.build_call("brasslua_rt_close_push", Type::void_type(), {emitBox(st, rhs_mv)});
                    }
                }
            } else if constexpr (std::is_same_v<T, AssignStmt>) {
                // Lua 5.4 evaluates LHS table/key subexpressions left-to-right BEFORE
                // RHS expressions and BEFORE performing any stores.
                struct PreTarget {
                    BValue* tbl_bits = nullptr;
                    MirValue key_mv{};
                };
                std::vector<PreTarget> pre_targets(s.targets.size());
                for (size_t i = 0; i < s.targets.size(); ++i) {
                    const Expr& tgt = *s.targets[i];
                    if (const auto* idx = std::get_if<IndexExpr>(&tgt.node)) {
                        pre_targets[i].tbl_bits = emitBox(st, lowerExpr(st, *idx->table));
                        pre_targets[i].key_mv = lowerExpr(st, *idx->index);
                    } else if (const auto* fld = std::get_if<FieldExpr>(&tgt.node)) {
                        pre_targets[i].tbl_bits = emitBox(st, lowerExpr(st, *fld->table));
                    }
                }

                bool expand_last = !s.values.empty() && s.targets.size() > s.values.size() &&
                                   isCallOrVararg(*s.values.back());
                std::vector<MirValue> rhs_vals;
                rhs_vals.reserve(s.values.size());
                for (size_t i = 0; i < s.values.size(); ++i) {
                    const bool multi = expand_last && i + 1 == s.values.size();
                    rhs_vals.push_back(multi ? lowerMultiExpr(st, *s.values[i]) : lowerExpr(st, *s.values[i]));
                }

                std::vector<MirValue> final_rhs;
                final_rhs.reserve(s.targets.size());
                for (size_t i = 0; i < s.targets.size(); ++i) {
                    if (i < rhs_vals.size()) {
                        if (expand_last && i + 1 == rhs_vals.size()) {
                            BValue* m0 = b.build_call("brasslua_rt_get_multiret", Type::i64(), {b.build_iconst_i64(0)});
                            final_rhs.push_back(MirValue{m0, Rep::Boxed});
                        } else {
                            final_rhs.push_back(rhs_vals[i]);
                        }
                    } else if (expand_last) {
                        size_t m_idx = i - (rhs_vals.size() - 1);
                        BValue* mv = b.build_call("brasslua_rt_get_multiret", Type::i64(),
                                                 {b.build_iconst_i64(static_cast<int64_t>(m_idx))});
                        final_rhs.push_back(MirValue{mv, Rep::Boxed});
                    } else {
                        final_rhs.push_back(MirValue{b.build_iconst_i64(static_cast<int64_t>(kNilBits)), Rep::Boxed});
                    }
                }

                // Store right-to-left (Lua 5.4 order) using pre-evaluated targets
                for (size_t k = s.targets.size(); k > 0; --k) {
                    const size_t i = k - 1;
                    const Expr& tgt = *s.targets[i];
                    if (const auto* id = std::get_if<IdentExpr>(&tgt.node)) {
                        storeVar(st, id->symbol_id, id->name, id->intern_id, final_rhs[i]);
                    } else if (const auto* idx = std::get_if<IndexExpr>(&tgt.node)) {
                        emitIndexStoreValues(st, *idx, pre_targets[i].tbl_bits, pre_targets[i].key_mv, final_rhs[i]);
                    } else if (const auto* fld = std::get_if<FieldExpr>(&tgt.node)) {
                        uint32_t id = fld->intern_id != 0 ? fld->intern_id : rt_.internString(fld->field);
                        emitFieldSet(st, pre_targets[i].tbl_bits, id, emitBox(st, final_rhs[i]));
                    }
                }
            } else if constexpr (std::is_same_v<T, ExprStmt>) {
                (void)lowerExpr(st, *s.expr);
            } else if constexpr (std::is_same_v<T, BlockStmt>) {
                pushScope(st);
                BValue* close_mark = stmtsHaveClose(s.body)
                    ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                    : nullptr;
                lowerBlockStmts(st, s.body);
                if (!st.isTerminated() && close_mark) {
                    b.build_call("brasslua_rt_close_to", Type::void_type(),
                                 {close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                }
                popScope(st);
            } else if constexpr (std::is_same_v<T, IfStmt>) {
                BasicBlock* merge_bb = st.newBlock("if_end");
                for (size_t i = 0; i < s.branches.size(); ++i) {
                    const auto& br = s.branches[i];
                    MirValue cond_mv = lowerExpr(st, *br.condition);
                    BValue* cond_bit = emitTruthinessBit(st, cond_mv);

                    BasicBlock* then_bb = st.newBlock("if_then");
                    BasicBlock* next_bb = (i + 1 < s.branches.size() || !s.else_body.empty())
                                              ? st.newBlock("if_next")
                                              : merge_bb;
                    b.build_br_if(cond_bit, then_bb, next_bb);

                    b.position_at_end(then_bb);
                    pushScope(st);
                    BValue* close_mark = stmtsHaveClose(br.body)
                        ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                        : nullptr;
                    lowerBlockStmts(st, br.body);
                    if (!st.isTerminated() && close_mark) {
                        b.build_call("brasslua_rt_close_to", Type::void_type(),
                                     {close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                    }
                    popScope(st);
                    if (!st.isTerminated()) {
                        b.build_br(merge_bb);
                    }
                    b.position_at_end(next_bb);
                }
                if (!s.else_body.empty()) {
                    pushScope(st);
                    BValue* close_mark = stmtsHaveClose(s.else_body)
                        ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                        : nullptr;
                    lowerBlockStmts(st, s.else_body);
                    if (!st.isTerminated() && close_mark) {
                        b.build_call("brasslua_rt_close_to", Type::void_type(),
                                     {close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                    }
                    popScope(st);
                    if (!st.isTerminated()) {
                        b.build_br(merge_bb);
                    }
                }
                b.position_at_end(merge_bb);
            } else if constexpr (std::is_same_v<T, WhileStmt>) {
                BasicBlock* cond_bb = st.newBlock("while_cond");
                BasicBlock* body_bb = st.newBlock("while_body");
                BasicBlock* end_bb = st.newBlock("while_end");

                b.build_br(cond_bb);
                b.position_at_end(cond_bb);
                MirValue cond_mv = lowerExpr(st, *s.condition);
                BValue* cond_bit = emitTruthinessBit(st, cond_mv);
                b.build_br_if(cond_bit, body_bb, end_bb);

                b.position_at_end(body_bb);
                BValue* close_mark = stmtsHaveClose(s.body)
                    ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                    : nullptr;
                st.loops.push_back(LoopContext{end_bb, close_mark});
                pushScope(st);
                lowerBlockStmts(st, s.body);
                if (!st.isTerminated() && close_mark) {
                    b.build_call("brasslua_rt_close_to", Type::void_type(),
                                 {close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                }
                popScope(st);
                st.loops.pop_back();
                if (!st.isTerminated()) {
                    b.build_br(cond_bb);
                }
                b.position_at_end(end_bb);
            } else if constexpr (std::is_same_v<T, RepeatStmt>) {
                BasicBlock* body_bb = st.newBlock("repeat_body");
                BasicBlock* end_bb = st.newBlock("repeat_end");

                b.build_br(body_bb);
                b.position_at_end(body_bb);
                BValue* close_mark = stmtsHaveClose(s.body)
                    ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                    : nullptr;
                st.loops.push_back(LoopContext{end_bb, close_mark});
                pushScope(st);
                lowerBlockStmts(st, s.body);
                if (!st.isTerminated()) {
                    MirValue cond_mv = lowerExpr(st, *s.until_cond);
                    BValue* cond_bit = emitTruthinessBit(st, cond_mv);
                    if (close_mark) {
                        b.build_call("brasslua_rt_close_to", Type::void_type(),
                                     {close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                    }
                    popScope(st);
                    b.build_br_if(cond_bit, end_bb, body_bb);
                } else {
                    popScope(st);
                }
                st.loops.pop_back();
                b.position_at_end(end_bb);
            } else if constexpr (std::is_same_v<T, NumericForStmt>) {
                lowerNumericFor(st, s);
            } else if constexpr (std::is_same_v<T, GenericForStmt>) {
                // Evaluate iterator quadruplet: iter_fn, state, ctrl_var, closing_val
                BValue* nil_c = b.build_iconst_i64(static_cast<int64_t>(kNilBits));
                BValue* iter_vals[4] = {nil_c, nil_c, nil_c, nil_c};
                const bool expand_last = !s.iter_exprs.empty() && s.iter_exprs.size() < 4 &&
                                         isCallOrVararg(*s.iter_exprs.back());
                for (size_t i = 0; i < s.iter_exprs.size(); ++i) {
                    const bool multi = expand_last && i + 1 == s.iter_exprs.size();
                    MirValue ev = multi ? lowerMultiExpr(st, *s.iter_exprs[i]) : lowerExpr(st, *s.iter_exprs[i]);
                    if (multi) {
                        for (size_t j = i; j < 4; ++j) {
                            iter_vals[j] = b.build_call("brasslua_rt_get_multiret", Type::i64(),
                                                        {b.build_iconst_i64(static_cast<int64_t>(j - i))});
                        }
                    } else if (i < 4) {
                        iter_vals[i] = emitBox(st, ev);
                    }
                }
                BValue* iter_fn = iter_vals[0];
                BValue* state_v = iter_vals[1];
                BValue* ctrl_v = iter_vals[2];
                BValue* closing_v = iter_vals[3];

                const bool may_have_closing = s.iter_exprs.size() >= 4 || expand_last;
                BValue* for_close_mark = nullptr;
                if (may_have_closing) {
                    for_close_mark = b.build_call("brasslua_rt_close_mark", Type::i64(), {});
                    BasicBlock* push_bb = st.newColdBlock("gfor_close_push");
                    BasicBlock* after_push_bb = st.newBlock("gfor_after_push");
                    b.build_br_if(b.build_ne(closing_v, nil_c), push_bb, after_push_bb);
                    b.position_at_end(push_bb);
                    b.build_call("brasslua_rt_close_push", Type::void_type(), {closing_v});
                    b.build_br(after_push_bb);
                    b.position_at_end(after_push_bb);
                }

                BValue* ctrl_slot = st.emitEntrySlots(1);
                b.build_store(Type::i64(), ctrl_slot, 0, ctrl_v);

                BasicBlock* cond_bb = st.newBlock("gfor_cond");
                BasicBlock* body_bb = st.newBlock("gfor_body");
                BasicBlock* end_bb = st.newBlock("gfor_end");

                b.build_br(cond_bb);
                b.position_at_end(cond_bb);
                BValue* cur_ctrl = b.build_load(Type::i64(), ctrl_slot, 0);
                BValue* next_ctrl = b.build_call("brasslua_rt_call_2", Type::i64(), {iter_fn, state_v, cur_ctrl});
                BValue* is_nil = b.build_eq(next_ctrl, nil_c);
                b.build_br_if(is_nil, end_bb, body_bb);

                b.position_at_end(body_bb);
                b.build_store(Type::i64(), ctrl_slot, 0, next_ctrl);
                BValue* body_close_mark = stmtsHaveClose(s.body)
                    ? b.build_call("brasslua_rt_close_mark", Type::i64(), {})
                    : nullptr;
                st.loops.push_back(LoopContext{end_bb, body_close_mark});
                pushScope(st);
                for (size_t i = 0; i < s.var_names.size(); ++i) {
                    uint32_t sym_id = i < s.var_symbol_ids.size() ? s.var_symbol_ids[i] : 0;
                    bool cap = i < s.var_is_captured.size() ? s.var_is_captured[i] : false;
                    defineLocal(st, sym_id, Rep::Boxed, cap);
                    BValue* mv = (i == 0)
                                    ? next_ctrl
                                    : b.build_call("brasslua_rt_get_multiret", Type::i64(),
                                                   {b.build_iconst_i64(static_cast<int64_t>(i))});
                    storeVar(st, sym_id, s.var_names[i], 0, MirValue{mv, Rep::Boxed});
                }
                lowerBlockStmts(st, s.body);
                if (!st.isTerminated() && body_close_mark) {
                    b.build_call("brasslua_rt_close_to", Type::void_type(), {body_close_mark, nil_c});
                }
                popScope(st);
                st.loops.pop_back();
                if (!st.isTerminated()) {
                    b.build_br(cond_bb);
                }
                b.position_at_end(end_bb);
                if (for_close_mark) {
                    BasicBlock* close_bb = st.newColdBlock("gfor_close_end");
                    BasicBlock* done_bb = st.newBlock("gfor_done");
                    b.build_br_if(b.build_ne(closing_v, nil_c), close_bb, done_bb);
                    b.position_at_end(close_bb);
                    b.build_call("brasslua_rt_close_to", Type::void_type(), {for_close_mark, nil_c});
                    b.build_br(done_bb);
                    b.position_at_end(done_bb);
                }
            } else if constexpr (std::is_same_v<T, FuncDefStmt>) {
                std::string debug_name = (s.path.size() == 1 && s.method.empty()) ? s.path[0] : "";
                if (s.is_local && !debug_name.empty()) {
                    defineLocal(st, s.root_symbol_id, Rep::Boxed, s.root_is_captured);
                }
                uint32_t fn_sym_id = (s.path.size() == 1 && s.method.empty()) ? s.root_symbol_id : 0;
                CompiledFuncSig sig = compileFuncBody(&st, debug_name, fn_sym_id, s.func, !s.method.empty());
                BValue* fn_addr = b.build_func_addr(sig.boxed_symbol);
                BValue* unboxed_addr = sig.has_unboxed ? b.build_func_addr(sig.unboxed_symbol)
                                                      : b.build_iconst_i64(0);
                BValue* uv_cnt = b.build_iconst_i32(static_cast<int32_t>(sig.captured_vars.size()));
                BValue* arity_c = b.build_iconst_i32(static_cast<int32_t>(sig.arity));
                BValue* cl_bits = b.build_call("brasslua_rt_closure_new", Type::i64(),
                                              {fn_addr, unboxed_addr, uv_cnt, arity_c});

                if (!sig.captured_vars.empty()) {
                    BValue* payload_mask = b.build_iconst_i64(static_cast<int64_t>(kPayloadMask));
                    BValue* cl_ptr = b.build_and(cl_bits, payload_mask);
                    BValue* uvs_ptr = b.build_load(Type::ptr(), cl_ptr, static_cast<int32_t>(offsetof(LuaClosure, upvalues)));
                    for (size_t u = 0; u < sig.captured_vars.size(); ++u) {
                        LocalVarInfo* ploc = lookupLocal(st, sig.captured_vars[u].symbol_id);
                        if (ploc && ploc->is_upvalue) {
                            BValue* uv_ptr = ploc->slot_ptr;
                            if (!uv_ptr && st.closure_arg) {
                                BValue* parent_uvs = b.build_load(Type::ptr(), st.closure_arg,
                                                                  static_cast<int32_t>(offsetof(LuaClosure, upvalues)));
                                uv_ptr = b.build_load(Type::ptr(), parent_uvs,
                                                      static_cast<int32_t>(ploc->upvalue_idx * 8));
                            }
                            if (uv_ptr) {
                                b.build_store(Type::ptr(), uvs_ptr, static_cast<int32_t>(u * 8), uv_ptr);
                            }
                        }
                    }
                }

                if (s.path.size() == 1 && s.method.empty()) {
                    storeVar(st, s.root_symbol_id, s.path[0], 0, MirValue{cl_bits, Rep::Boxed});
                } else if (!s.path.empty()) {
                    MirValue base = loadVar(st, s.root_symbol_id, s.path[0], 0);
                    for (size_t i = 1; i + (s.method.empty() ? 1 : 0) < s.path.size(); ++i) {
                        base = MirValue{emitFieldGet(st, emitBox(st, base), rt_.internString(s.path[i])), Rep::Boxed};
                    }
                    const std::string& final_field = s.method.empty() ? s.path.back() : s.method;
                    emitFieldSet(st, emitBox(st, base), rt_.internString(final_field), cl_bits);
                }
            } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                if (st.is_unboxed_variant) {
                    if (s.values.empty()) {
                        BValue* def_v = st.expected_return_rep == Rep::Float64
                                           ? b.build_fconst_f64(0.0)
                                           : b.build_iconst_i64(0);
                        b.build_ret(def_v);
                    } else {
                        MirValue mv = lowerExpr(st, *s.values[0]);
                        MirValue coerced = coerceToRep(st, mv, st.expected_return_rep);
                        b.build_ret(coerced.val);
                    }
                    return;
                }

                auto emitFnClose = [&]() {
                    if (st.fn_close_mark) {
                        b.build_call("brasslua_rt_close_to", Type::void_type(),
                                     {st.fn_close_mark, b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                    }
                };

                if (s.values.empty()) {
                    emitFnClose();
                    BValue* zero = b.build_iconst_i64(0);
                    b.build_call("brasslua_rt_set_multiret", Type::void_type(), {zero, zero});
                    b.build_ret(b.build_iconst_i64(static_cast<int64_t>(kNilBits)));
                    return;
                }

                // Tail call or vararg (`return f(...)`, `return obj:m(...)`, `return ...`):
                // forward multi-return buffer untouched (close_to preserves multiret!)
                if (s.values.size() == 1 && isCallOrVararg(*s.values[0])) {
                    MirValue mv = lowerMultiExpr(st, *s.values[0]);
                    BValue* boxed = emitBox(st, mv);
                    emitFnClose();
                    b.build_ret(boxed);
                    return;
                }

                if (s.values.size() == 1) {
                    MirValue mv = lowerExpr(st, *s.values[0]);
                    BValue* boxed = emitBox(st, mv);
                    emitFnClose();
                    // One value: whatever a call before it left in the multiret
                    // buffer is not this function's result.
                    auto slot = reinterpret_cast<intptr_t>(rt_.multiRetModeSlot());
                    b.build_store(Type::i8(), b.build_iconst_i64(slot), 0, b.build_trunc_i8(b.build_iconst_i32(0)));
                    b.build_ret(boxed);
                    return;
                }

                bool last_is_multiret = isCallOrVararg(*s.values.back());
                if (last_is_multiret) {
                    size_t fixed_count = s.values.size() - 1;
                    BValue* ret_buf = st.emitEntrySlots(static_cast<uint32_t>(fixed_count));
                    for (size_t i = 0; i < fixed_count; ++i) {
                        MirValue mv = lowerExpr(st, *s.values[i]);
                        BValue* boxed = emitBox(st, mv);
                        b.build_store(Type::i64(), ret_buf, static_cast<int32_t>(i * 8), boxed);
                    }
                    (void)lowerMultiExpr(st, *s.values.back());
                    BValue* r0 = b.build_call("brasslua_rt_prepend_multiret", Type::i64(),
                                              {ret_buf, b.build_iconst_i64(static_cast<int64_t>(fixed_count))});
                    emitFnClose();
                    b.build_ret(r0);
                    return;
                }

                BValue* ret_buf = st.emitEntrySlots(static_cast<uint32_t>(s.values.size()));
                BValue* r0 = nullptr;
                for (size_t i = 0; i < s.values.size(); ++i) {
                    MirValue mv = lowerExpr(st, *s.values[i]);
                    BValue* boxed = emitBox(st, mv);
                    if (i == 0) r0 = boxed;
                    b.build_store(Type::i64(), ret_buf, static_cast<int32_t>(i * 8), boxed);
                }
                b.build_call("brasslua_rt_set_multiret", Type::void_type(),
                             {ret_buf, b.build_iconst_i64(static_cast<int64_t>(s.values.size()))});
                emitFnClose();
                b.build_ret(r0);
            } else if constexpr (std::is_same_v<T, BreakStmt>) {
                if (!st.loops.empty()) {
                    if (st.loops.back().close_mark) {
                        b.build_call("brasslua_rt_close_to", Type::void_type(),
                                     {st.loops.back().close_mark,
                                      b.build_iconst_i64(static_cast<int64_t>(kNilBits))});
                    }
                    b.build_br(st.loops.back().break_block);
                }
            } else if constexpr (std::is_same_v<T, GotoStmt>) {
                auto it = st.label_blocks.find(s.label);
                if (it == st.label_blocks.end()) {
                    BasicBlock* lbb = st.newBlock("lbl_" + s.label);
                    st.label_blocks[s.label] = lbb;
                    b.build_br(lbb);
                } else {
                    b.build_br(it->second);
                }
            } else if constexpr (std::is_same_v<T, LabelStmt>) {
                if (!st.defined_labels.insert(s.label).second) {
                    throw std::runtime_error("label '" + s.label + "' already defined");
                }
                BasicBlock* lbb = nullptr;
                auto it = st.label_blocks.find(s.label);
                if (it == st.label_blocks.end()) {
                    lbb = st.newBlock("lbl_" + s.label);
                    st.label_blocks[s.label] = lbb;
                } else {
                    lbb = it->second;
                }
                if (!st.isTerminated()) {
                    b.build_br(lbb);
                }
                b.position_at_end(lbb);
            }
        },
        stmt.node);
}

} // namespace brasslua
