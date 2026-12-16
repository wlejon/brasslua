-- String patterns, numeric/integer coercion, bitwise ops, GC & hot-loop tier-up stress.
local function opaque(x) return select(1, x) end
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

-- 1. String pattern edge cases (captures, %f, %b, escapes, empty matches, embedded NULs, gsub)
do
  -- Embedded NUL bytes in subject and patterns
  local nul = "a\0b\0c"
  show("nul_len", #nul, nul:byte(2), nul:find("\0"), nul:find("%z") or "none")
  local nul_sub, nul_cnt = nul:gsub("\0", ":")
  show("nul_gsub", nul_sub, nul_cnt)

  -- Frontier %f at start, middle, end
  local words = {}
  for w in ("foo_bar 123 Baz"):gmatch("%f[%a]%a+") do words[#words + 1] = w end
  show("frontier", table.concat(words, ","))
  show("frontier_edge", ("abc"):find("%f[%z]"), ("abc"):find("%f[%a]"))

  -- Balanced %b nested & unmatched
  show("bal1", ("a (b (c) d) e"):match("%b()"))
  show("bal2", ("a (b (c) d e"):match("%b()"))
  show("bal3", ("x<<a>>y"):match("%b<>"))

  -- Captures: nested, back-references, position captures, empty captures
  show("cap_nested", ("abcdef"):match("((a(b))c(d))"))
  show("cap_backref", ("xyyx"):match("(.)(.)%2%1"))
  show("cap_empty", ("abc"):match("()()a()"))

  -- gsub with table, function, multiple captures, empty matches, replacement limit
  local rep_tbl = { a = "A", b = false }
  show("gsub_tbl", ("abc"):gsub("%a", rep_tbl))
  local seen = {}
  local gs, gn = ("10+20+30"):gsub("(%d+)", function(d)
    seen[#seen + 1] = d
    return tonumber(d) * 2
  end, 2)
  show("gsub_fn_lim", gs, gn, table.concat(seen, ","))
  show("gsub_empty", ("ab"):gsub("x*", "!"))
  show("gsub_anchor", ("aaa"):gsub("^a", "X"), ("aaa"):gsub("a$", "X"))

  -- string.pack / unpack / format additional edge cases
  local packed = string.pack("<bBhHi4I4fdz", -5, 250, -1000, 60000, -123456, 3000000000, 1.5, -2.25, "hi")
  local a, b, c, d, e, f, g, h, s, nxt = string.unpack("<bBhHi4I4fdz", packed)
  show("pack_rt", a, b, c, d, e, f, g, h, s, nxt == #packed + 1)
  show("fmt_edge", string.format("%+06d|%-6d|%#x|%08X|%.0f", 7, 7, 15, 255, 2.0))
end

-- 2. Numeric & integer coercion, wraparound, -0.0, NaN, bitwise ops
do
  local maxi, mini = math.maxinteger, math.mininteger
  show("i64_wrap", maxi + 1 == mini, mini - 1 == maxi, -mini == mini, maxi * 2, mini * -1 == mini)
  show("i64_div_mod",
    mini // -1 == mini, mini % -1 == 0,
    (-7) // 3, (-7) % 3, 7 // (-3), 7 % (-3),
    (-7.0) // 3, (-7.0) % 3, 7.0 // (-3), 7.0 % (-3))
  show("i64_div_zero", err_ok(function() return 1 // 0 end), err_ok(function() return 1 % 0 end))
  show("f64_div_zero", 1 / 0 == math.huge, -1 / 0 == -math.huge, (0 / 0) ~= (0 / 0))
  show("f64_mod_zero", (1.0 % 0.0) ~= (1.0 % 0.0), (1.0 // 0.0) == math.huge)

  -- -0.0 behavior
  local nz = -0.0
  show("neg_zero_cmp", nz == 0, nz == 0.0, nz < 0, nz > 0, nz <= 0, nz >= 0, 1 / nz == -math.huge)

  -- NaN comparisons (all relational comparisons false, ~= true)
  local nan = 0.0 / 0.0
  show("nan_cmp",
    nan == nan, nan ~= nan, nan < nan, nan <= nan, nan > nan, nan >= nan,
    nan == 0, nan < 0, nan <= 0, nan > 0, nan >= 0,
    0 == nan, 0 < nan, 0 <= nan, 0 > nan, 0 >= nan)
  -- Opaque NaN comparisons (defeat constant folding)
  local onan = opaque(nan)
  local oz = opaque(0)
  show("onan_cmp", onan == onan, onan ~= onan, onan < oz, onan <= oz, oz < onan, oz <= onan)

  -- Exact int64 vs float64 comparison around 2^53 and 2^63
  local two53 = 1 << 53
  local f53 = two53 + 0.0
  show("cmp_2_53",
    two53 == f53, (two53 + 1) == f53, (two53 - 1) == f53,
    (two53 - 1) < f53, two53 < f53, (two53 + 1) > f53, (two53 + 1) < f53)
  show("cmp_2_63",
    maxi < 9223372036854775808.0, maxi == 9223372036854775808.0,
    mini == -9223372036854775808.0, mini < -9223372036854775808.0, mini > -9223372036854775808.0)

  -- String-to-number coercion in arithmetic (bitwise does NOT coerce strings in Lua 5.4)
  show("str_arith",
    "10" + "20", math.type("10" + "20"),
    "10.0" + "20", math.type("10.0" + "20"),
    " 0x1p3 " + 1)
  show("str_bit_err",
    err_ok(function() return "0xff" & 15 end),
    err_ok(function() return ~"0" end),
    err_ok(function() return "1" << 4 end))
  show("bit_shifts",
    1 << 0, 1 << 63 == mini, 1 << 64, 1 << -1,
    mini >> 63, mini >> 64, (-1) >> 1 == maxi, (-1) >> 63,
    1 >> -4, 1 << -64, 1 >> math.mininteger)
  show("bit_float_err",
    err_ok(function() return 1.5 & 1 end),
    err_ok(function() return ~1.5 end),
    err_ok(function() return 1 << 1.5 end))
  show("math_0arg_err",
    err_ok(math.abs), err_ok(math.floor), err_ok(math.ceil), err_ok(math.sqrt))

  -- BoxedInt64 (> 2^47) in tables, comparisons, arithmetic, loops + lexer edge cases
  local big1 = (1 << 55) + 123
  local big2 = (1 << 55) + 123
  local big3 = (1 << 55) + 124
  local bt = {}
  bt[big1] = "found_big"
  show("boxed_i64", big1 == big2, rawequal(big1, big2), bt[big2], bt[big3], big1 < big3, big3 - big1)
  local bs = 0
  for i = 1, 1500 do bs = bs + big1; bs = bs - big2 end
  show("boxed_i64_loop", bs, math.type(bs))
  local lex_s = "a\z
                 b\x41\u{42}\067"
  show("lex_edges", lex_s, 0x1.8p+2 + 0x0.fp4)
end

-- 3. Hot-loop Tier-2 / OSR + deopt + GC pressure + pcall/xpcall inside hot loops
do
  -- Hot counted loop triggering Tier-2 + OSR with allocation + GC + table rehash
  local function hot_rehash(n)
    local t = {}
    local acc = 0
    for i = 1, n do
      local k = "k" .. (i % 64)
      t[k] = (t[k] or 0) + i
      t[i] = i * 3
      if i % 300 == 0 then
        t["k" .. (i % 32)] = nil
        collectgarbage("step")
      end
      acc = acc + t[i]
    end
    return acc, #t
  end
  show("hot_rehash", hot_rehash(2500))

  -- Hot loop with speculation deopt mid-loop (int -> float -> string -> table+metamethod)
  local mt_add = { __add = function(a, b)
    return (type(a) == "table" and a.v or a) + (type(b) == "table" and b.v or b)
  end }
  local function hot_spec(arr)
    local sum = 0
    for i = 1, #arr do
      sum = sum + arr[i]
    end
    return sum
  end
  local a1 = {}
  for i = 1, 2000 do a1[i] = i end
  show("spec1", hot_spec(a1))
  a1[1500] = opaque(1.5)
  show("spec2", hot_spec(a1))
  a1[1600] = opaque("2.5")
  show("spec3", hot_spec(a1))
  a1[1700] = opaque(setmetatable({ v = 100 }, mt_add))
  show("spec4", hot_spec(a1))

  -- pcall / xpcall throwing inside hot compiled loop
  local function maybe_throw(x)
    if x % 250 == 0 then error(x) end
    return x * 2
  end
  local ok_sum, err_sum, xp_sum = 0, 0, 0
  for i = 1, 2000 do
    local ok, v = pcall(maybe_throw, i)
    if ok then ok_sum = ok_sum + v else err_sum = err_sum + v end
    if i % 500 == 0 then
      local xok, xv = xpcall(maybe_throw, function(e) return e + 1 end, i)
      if not xok then xp_sum = xp_sum + xv end
    end
  end
  show("hot_pcall", ok_sum, err_sum, xp_sum)
end
