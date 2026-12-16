-- Metatables & <close> stress & conformance:
-- __index/__newindex chains, functions, dynamic mutation mid-loop, cycles,
-- all arithmetic/bitwise/comparison/len/concat/call/tostring/pairs/close/gc metamethods.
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

-- 1. __index / __newindex chains (depth 5) and functions
do
  local root = { r = 100 }
  local c1 = setmetatable({ a = 1 }, { __index = root })
  local c2 = setmetatable({ b = 2 }, { __index = c1 })
  local c3 = setmetatable({ c = 3 }, { __index = c2 })
  local c4 = setmetatable({}, { __index = function(self, k)
    if k == "dyn" then return 999 end
    return c3[k]
  end })
  show("index_chain", c4.c, c4.b, c4.a, c4.r, c4.dyn, c4.missing)

  local store = {}
  local w1 = setmetatable({}, { __newindex = store })
  local w2 = setmetatable({}, { __newindex = w1 })
  w2.foo = "bar"
  w2[7] = "seven"
  show("newindex_chain", rawget(w2, "foo"), rawget(w1, "foo"), store.foo, store[7])
  -- Overwriting an existing key does NOT trigger __newindex
  rawset(w2, "own", 1)
  w2.own = 2
  show("newindex_existing", rawget(w2, "own"), store.own)
end

-- 2. Dynamic mutation of metatables BEFORE and MID-LOOP (tests compiled caches & flags)
do
  local mt = {}
  local t = setmetatable({ x = 1 }, mt)
  local acc = 0
  for i = 1, 2500 do
    if i == 1200 then
      mt.__index = { y = 10 }
    elseif i == 1800 then
      mt.__index = function(_, k) return k == "y" and 20 or nil end
    elseif i == 2200 then
      mt.__index = nil
    end
    acc = acc + (t.y or 0)
  end
  show("mt_mutate_index_loop", acc)

  local mt2 = {}
  local u = setmetatable({}, mt2)
  local writes = 0
  for i = 1, 2500 do
    if i == 1200 then
      mt2.__newindex = function(self, k, v) writes = writes + v end
    elseif i == 2000 then
      mt2.__newindex = nil
    end
    u.z = 1
    if i < 1200 then rawset(u, "z", nil) end
  end
  show("mt_mutate_newindex_loop", writes, rawget(u, "z"))

  local mt3 = {}
  local v = setmetatable({1, 2, 3}, mt3)
  show("mt_mutate_len_before", #v)
  mt3.__len = function() return 77 end
  show("mt_mutate_len_after", #v)
  mt3.__len = nil
  show("mt_mutate_len_cleared", #v)
end

-- 3. Cyclic __index / __newindex must raise an error
do
  local a = {}
  setmetatable(a, { __index = a })
  show("cyclic_index_ok", err_ok(function() return a.x end))

  local b = {}
  setmetatable(b, { __newindex = b })
  show("cyclic_newindex_ok", err_ok(function() b.x = 1 end))
end

-- 4. Full metamethod operator matrix
do
  local M = {}
  local function box(v) return setmetatable({ v = v }, M) end
  local function val(x) return type(x) == "table" and x.v or x end

  M.__add    = function(a, b) return box(val(a) + val(b)) end
  M.__sub    = function(a, b) return box(val(a) - val(b)) end
  M.__mul    = function(a, b) return box(val(a) * val(b)) end
  M.__div    = function(a, b) return box(val(a) / val(b)) end
  M.__idiv   = function(a, b) return box(val(a) // val(b)) end
  M.__mod    = function(a, b) return box(val(a) % val(b)) end
  M.__pow    = function(a, b) return box(val(a) ^ val(b)) end
  M.__unm    = function(a, b) return box(-a.v), b == a end
  M.__band   = function(a, b) return box(val(a) & val(b)) end
  M.__bor    = function(a, b) return box(val(a) | val(b)) end
  M.__bxor   = function(a, b) return box(val(a) ~ val(b)) end
  M.__bnot   = function(a, b) return box(~a.v) end
  M.__shl    = function(a, b) return box(val(a) << val(b)) end
  M.__shr    = function(a, b) return box(val(a) >> val(b)) end
  M.__concat = function(a, b) return tostring(val(a)) .. ":" .. tostring(val(b)) end
  M.__eq     = function(a, b) return a.v == b.v end
  M.__lt     = function(a, b) return a.v < b.v end
  M.__len    = function(a) return "len=" .. a.v end
  M.__tostring = function(a) return "Box(" .. a.v .. ")" end
  M.__call   = function(a, x, y) return a.v + (x or 0) + (y or 0) end

  local a, b = box(15), box(4)
  show("arith", (a + b).v, (a - b).v, (a * b).v, (a / b).v, (a // b).v, (a % b).v, (box(2) ^ box(5)).v)
  show("mixed_arith", (a + 5).v, (5 + a).v, (a * 2).v, (2 * a).v)
  show("unm_bnot", (-a).v, (~box(0)).v)
  show("bitops", (a & b).v, (a | b).v, (a ~ b).v, (b << 2).v, (a >> 1).v)
  show("concat", a .. b, a .. "!", "!" .. b)
  show("eq_lt_le", a == box(15), a == b, b < a, a < b, b <= a, a <= box(15), a <= b, a >= b, a > b)
  show("len_str_call", #a, tostring(a), a(10, 20))

  -- Chained __call
  local callable1 = setmetatable({}, { __call = function(_, _, x) return x * 3 end })
  local callable2 = setmetatable({}, { __call = callable1 })
  show("call_chain", callable2(7))

  -- __tostring returning non-string (number is ok in Lua 5.4, table/nil/bool must error)
  local ts_num = setmetatable({}, { __tostring = function() return 42 end })
  local ts_tbl = setmetatable({}, { __tostring = function() return {} end })
  local ts_self = {}
  setmetatable(ts_self, { __tostring = function(s) return s end })
  show("tostring_num", tostring(ts_num))
  show("tostring_bad", err_ok(tostring, ts_tbl), err_ok(tostring, ts_self))

  -- __unm / __bnot / __len receive 2 args (a, a) in Lua 5.4
  local n_unm, n_bnot, n_len = 0, 0, 0
  local probe = setmetatable({}, {
    __unm = function(...) n_unm = select("#", ...) return 1 end,
    __bnot = function(...) n_bnot = select("#", ...) return 2 end,
    __len = function(...) n_len = select("#", ...) return 3 end,
  })
  local _ = -probe, ~probe, #probe
  show("unary_argc", n_unm, n_bnot, n_len)
end

-- 5. __pairs and protected __metatable
do
  local t = setmetatable({}, {
    __pairs = function()
      local i = 0
      local data = {"p", "q", "r"}
      return function()
        i = i + 1
        if data[i] then return i, data[i] end
      end
    end,
    __metatable = "locked",
  })
  local out = {}
  for k, v in pairs(t) do out[#out + 1] = k .. "=" .. v end
  show("pairs_mm", table.concat(out, ","), getmetatable(t), err_ok(setmetatable, t, {}))
end

-- 6. <close> variables across do, if, while, repeat, for, break, return, error
do
  local log = {}
  local function mk(name)
    return setmetatable({ name = name }, {
      __close = function(self, err)
        log[#log + 1] = self.name .. (err ~= nil and ("!" .. tostring(err)) or "")
      end
    })
  end

  if true then
    local a <close> = mk("ifT")
    log[#log + 1] = "inIfT"
  end
  if false then
    local b <close> = mk("ifF")
  end
  log[#log + 1] = "afterIf"

  for i = 1, 3 do
    local c <close> = mk("for" .. i)
    if i == 2 then break end
  end
  log[#log + 1] = "afterFor"

  local k = 0
  while k < 2 do
    k = k + 1
    local w <close> = mk("w" .. k)
  end

  local r = 0
  repeat
    r = r + 1
    local rp <close> = mk("r" .. r)
  until r == 2

  -- nil and false are valid <close> values (ignored)
  do
    local n <close> = nil
    local f <close> = false
    log[#log + 1] = "nilfalse"
  end

  -- return evaluates return expressions BEFORE closing <close> vars
  local function ret_order()
    local state = { v = "before" }
    local x <close> = setmetatable({}, {
      __close = function() state.v = "after"; log[#log + 1] = "retClose" end
    })
    return state.v
  end
  local rv = ret_order()
  log[#log + 1] = "rv=" .. rv

  -- Error inside scope still closes <close> variables with the error object
  local ok_err = pcall(function()
    local e1 <close> = mk("e1")
    local e2 <close> = mk("e2")
    error("boom", 0)
  end)
  log[#log + 1] = "ok=" .. tostring(ok_err)

  -- Non-closable value errors immediately at declaration
  local decl_reached = false
  local ok_bad = pcall(function()
    local bad <close> = 123
    decl_reached = true
  end)
  show("close_bad", ok_bad, decl_reached)
  show("close_log", table.concat(log, ","))
end
