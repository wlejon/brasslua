-- Coroutines, upvalues/closures, varargs/multi-return, evaluation order & GC stress.
local function show(...)
  local t = table.pack(...)
  local out = {}
  for i = 1, t.n do out[i] = tostring(t[i]) end
  print(table.concat(out, " | "))
end
local function err_ok(f, ...)
  local ok = pcall(f, ...)
  return ok
end

-- 1. Nested coroutines, status transitions, error propagation, dead coroutine checks
do
  local main_co, is_main = coroutine.running()
  show("main_co", is_main, coroutine.status(main_co), coroutine.isyieldable(), coroutine.isyieldable(main_co))

  local inner = coroutine.create(function(x)
    local cur, im = coroutine.running()
    local a = coroutine.yield(x + 1, im, coroutine.isyieldable())
    local b = coroutine.yield(a * 2)
    return b + 100
  end)

  local outer = coroutine.create(function(v)
    local ok1, r1, im, yld = coroutine.resume(inner, v)
    local mid = coroutine.yield(ok1, r1, im, yld, coroutine.status(inner), coroutine.status(main_co))
    local ok2, r2 = coroutine.resume(inner, mid)
    local fin = coroutine.yield(ok2, r2)
    local ok3, r3 = coroutine.resume(inner, fin)
    return ok3, r3, coroutine.status(inner)
  end)

  show("nested1", coroutine.resume(outer, 10))
  show("nested2", coroutine.resume(outer, 25))
  show("nested3", coroutine.resume(outer, 7))
  -- Dead coroutine checks
  local dead_ok = coroutine.resume(outer)
  show("dead_resume", dead_ok, coroutine.status(outer), coroutine.status(inner))

  -- Error propagation across yields (both resume and wrap)
  local eco = coroutine.create(function()
    coroutine.yield("step1")
    error(42)
  end)
  show("err_co1", coroutine.resume(eco))
  local eok, eval = coroutine.resume(eco)
  show("err_co2", eok, type(eval), eval, coroutine.status(eco))

  local ewrap = coroutine.wrap(function()
    coroutine.yield("w1")
    error("wrap_fail", 0)
  end)
  show("ewrap1", ewrap())
  show("ewrap2", err_ok(ewrap))

  -- Coroutine with live upvalues + GC during suspension
  local shared = 10
  local uco = coroutine.create(function()
    local local_tbl = { a = 1, b = "hello" }
    local function bump(d)
      shared = shared + d
      local_tbl.a = local_tbl.a + d
      return shared, local_tbl.a
    end
    local x1, y1 = bump(5)
    local d = coroutine.yield(x1, y1, local_tbl.b)
    local x2, y2 = bump(d)
    return x2, y2, local_tbl.b
  end)
  local ok1, a1, b1, s1 = coroutine.resume(uco)
  -- Trigger heavy allocation + GC while uco is suspended
  for i = 1, 500 do
    local _ = { i, "tmp_" .. i, { nested = i } }
  end
  collectgarbage()
  collectgarbage()
  local ok2, a2, b2, s2 = coroutine.resume(uco, 7)
  show("coro_gc_upval", ok1, a1, b1, s1, ok2, a2, b2, s2, shared)

  -- coroutine.close on suspended coroutine + xpcall inside coroutine
  local closed_co = coroutine.create(function()
    xpcall(function()
      coroutine.yield("inside_xpcall")
    end, function(e) return "caught:" .. tostring(e) end)
  end)
  show("coro_close1", coroutine.resume(closed_co))
  show("coro_close2", coroutine.close(closed_co), coroutine.status(closed_co))
  show("coro_close_dead", coroutine.close(closed_co))
end

-- 2. Upvalues & closures: open->closed, shared mutable upvalues, nested loop captures
do
  local function make_pair(init)
    local v = init
    local function get() return v end
    local function set(nv) v = nv end
    local function add(d) v = v + d return v end
    return get, set, add
  end
  local g1, s1, a1 = make_pair(10)
  local g2, s2, a2 = make_pair(100)
  a1(5); s2(200); a2(-30)
  show("shared_upvals", g1(), a1(2), g2(), a2(1))

  -- Nested loops capturing loop variables + inner locals
  local fns = {}
  for i = 1, 4 do
    local outer_v = i * 10
    for j = 1, 3 do
      local inner_v = outer_v + j
      fns[#fns + 1] = function(bump)
        inner_v = inner_v + bump
        return i, j, outer_v, inner_v
      end
    end
  end
  local sum_i, sum_v = 0, 0
  for k = 1, #fns do
    local ci, cj, co, cv = fns[k](1)
    sum_i = sum_i + ci * 10 + cj
    sum_v = sum_v + co + cv
  end
  show("nested_loop_caps", #fns, sum_i, sum_v)

  -- Generic for loop capturing loop variables
  local gfns = {}
  for k, v in ipairs({"alpha", "beta", "gamma"}) do
    gfns[k] = function() return k .. ":" .. v end
  end
  show("gfor_caps", gfns[1](), gfns[2](), gfns[3]())

  -- Repeat-until condition sees locals declared inside the loop body
  local rlog = {}
  local rcnt = 0
  repeat
    rcnt = rcnt + 1
    local stop = (rcnt == 3)
    rlog[#rlog + 1] = function() return rcnt, stop end
  until stop
  local r1, s1b = rlog[1]()
  local r3, s3b = rlog[3]()
  show("repeat_caps", #rlog, r1, s1b, r3, s3b)
end

-- 3. Deep recursion & mutual recursion + tail calls
do
  local function fact(n, acc)
    if n <= 1 then return acc end
    return fact(n - 1, acc * n)
  end
  show("tail_fact", fact(12, 1))

  local is_even, is_odd
  function is_even(n)
    if n == 0 then return true end
    return is_odd(n - 1)
  end
  function is_odd(n)
    if n == 0 then return false end
    return is_even(n - 1)
  end
  show("mutual_rec", is_even(200), is_odd(200), is_even(201), is_odd(201))
end

-- 4. Varargs, select, multi-return truncation/forwarding, >16-arg GC survival
do
  local function m3() return 10, 20, 30 end
  local function m0() end
  local function fwd(...) return ... end
  local function tail_m3() return m3() end
  local function paren_m3() return (m3()) end
  local function prefix_m3() return 1, 2, m3() end
  local function middle_m3() return m3(), 99 end

  show("multiret_fwd", select("#", fwd(1, nil, 3, nil)), fwd(1, nil, 3, nil))
  show("multiret_tail", select("#", tail_m3()), tail_m3())
  show("multiret_paren", select("#", paren_m3()), paren_m3())
  show("multiret_prefix", select("#", prefix_m3()), prefix_m3())
  show("multiret_middle", select("#", middle_m3()), middle_m3())
  show("multiret_empty", select("#", m0()), select("#", 1, m0()), select("#", m0(), 1))

  -- select with negative indices and out-of-range
  show("select_neg", select(-1, "a", "b", "c"))
  show("select_neg2", select(-2, "a", "b", "c"))
  show("select_past", select("#", select(10, "a", "b")))
  show("select_oob", err_ok(select, 0, "a"), err_ok(select, -5, "a"))

  -- Table constructor multi-return expansion & truncation
  local t1 = { m3() }
  local t2 = { (m3()) }
  local t3 = { m3(), 99 }
  local t4 = { 1, m3() }
  show("tbl_mret", #t1, table.concat(t1, ","), #t2, #t3, t3[1], t3[2], #t4, table.concat(t4, ","))

  -- >16-arg multi-return call with GC + allocation pressure inside callee
  local function make24()
    local r = {}
    for i = 1, 24 do r[i] = { id = i } end
    return table.unpack(r)
  end
  local function consume24(...)
    collectgarbage()
    collectgarbage()
    local junk = {}
    for i = 1, 1000 do junk[i] = { id = 99999, x = i, y = i * 2 } end
    local sum = 0
    local n = select("#", ...)
    for i = 1, n do
      sum = sum + select(i, ...).id
    end
    return n, sum
  end
  show("multiret_24_gc", consume24(make24()))

  -- Method call >16-arg multi-return with GC
  local obj = { base = 1000 }
  function obj:sum24(...)
    collectgarbage()
    local junk = {}
    for i = 1, 500 do junk[i] = { id = 88888 } end
    local s = self.base
    for i = 1, select("#", ...) do s = s + select(i, ...).id end
    return s
  end
  show("method_24_gc", obj:sum24(make24()))

  -- Multiple assignment evaluation order (Lua 5.4 §3.3.3: all expressions evaluated before stores)
  local idx = 1
  local arr = { 10, 20, 30 }
  idx, arr[idx] = 2, 99
  show("assign_order1", idx, arr[1], arr[2], arr[3])

  local x, y = 11, 22
  x, y = y, x
  local i2 = 2
  i2, arr[i2], arr[i2 + 1] = 3, 77, 88
  show("assign_order2", x, y, i2, arr[1], arr[2], arr[3])

  -- Single-ret stdlib functions invoking metamethods must not leak sub-call multiret
  local ts_obj = setmetatable({}, { __tostring = function() return "OBJ", "EXTRA" end })
  show("stdlib_multiret_iso", string.format("pre-%s", ts_obj))
  show("tostring_multiret_iso", select("#", tostring(ts_obj)), tostring(ts_obj))

  -- Generic for with multi-return as 2nd expression
  local function iter_tail() return { 5, 10, 15 }, 0 end
  local function iter_fn(s, i) i = i + 1; if s[i] then return i, s[i] end end
  local gsum = 0
  for k, v in iter_fn, iter_tail() do gsum = gsum + v end
  show("gfor_2expr", gsum)

  -- Error value preservation
  local ok_n, en = pcall(error, nil)
  local ok_f, ef = pcall(error, false)
  local etbl = { code = 404 }
  local ok_t, et = pcall(error, etbl)
  show("pcall_err_vals", ok_n, type(en), en, ok_f, type(ef), ef, ok_t, et == etbl, et.code)

  -- Reassigning a local function + upvalue mutated via metamethod + coroutine yield inside metamethod
  local function rf(x) return x + 1 end
  local ra = rf(5)
  rf = function(x) return x * 10 end
  show("reassign_local_fn", ra, rf(5))

  local ux = 1
  local ut = setmetatable({}, { __add = function() ux = 99; return 10 end })
  local function ug()
    local a = ux
    local r = ut + 1
    return a, ux, r
  end
  show("upval_mut_mm", ug())

  local ymt = {
    __add = function(a, b)
      local d = coroutine.yield("in_add", a.v + b)
      return a.v + b + d
    end,
    __index = function(_, k) return coroutine.yield("in_idx", k) end,
  }
  local yo = setmetatable({ v = 10 }, ymt)
  local yco = coroutine.create(function()
    local ok, res = pcall(function()
      return (yo + 5) + yo.magic
    end)
    return ok, res
  end)
  show("coro_mm1", coroutine.resume(yco))
  show("coro_mm2", coroutine.resume(yco, 100))
  show("coro_mm3", coroutine.resume(yco, 7))

  -- Generic for 4th to-be-closed value (normal exit, break, error)
  local glog = {}
  local function ggen(n)
    local cl = setmetatable({}, { __close = function(_, e) glog[#glog+1] = "gc" .. (e and "!" or "") end })
    local function it(mx, cur) cur = cur + 1; if cur <= mx then return cur end end
    return it, n, 0, cl
  end
  local gs1, gs2 = 0, 0
  for i in ggen(3) do gs1 = gs1 + i end
  for i in ggen(5) do gs2 = gs2 + i; if i == 2 then break end end
  pcall(function() for i in ggen(5) do if i == 2 then error("ge", 0) end end end)
  show("gfor_close", gs1, gs2, table.concat(glog, ","))
end
