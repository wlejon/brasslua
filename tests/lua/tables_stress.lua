-- Tables stress & conformance: array/hash transitions, sparse->dense migration,
-- resizing, nil deletions, rehash/GC during iteration, NaN/float/-0.0 keys,
-- table.move/insert/remove/sort/concat/pack/unpack, border & length edge cases.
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

-- 1. Sparse integer key in hash part followed by dense array growth past it
do
  local t = {}
  t[opaque(5000)] = "five_k"
  t[opaque(4097)] = "just_past_4096"
  t[opaque(8000)] = "eight_k"
  for i = 1, 4999 do t[i] = i end
  local len_t = #t
  show("sparse_dense", t[4097], t[5000], t[8000], t[len_t] ~= nil and t[len_t + 1] == nil)
  -- Ensure no duplicate keys when iterating
  local seen = {}
  local dup = 0
  for k, v in pairs(t) do
    if seen[k] then dup = dup + 1 end
    seen[k] = v
  end
  show("sparse_dups", dup, seen[4097], seen[5000], seen[8000])
end

-- 2. Array <-> hash resizing, nil deletions, holes, and border checks
do
  local t = {}
  for i = 1, 200 do t[i] = i * 2 end
  show("len200", #t, t[1], t[200])
  for i = 200, 101, -1 do t[i] = nil end
  show("len100", #t, t[100], t[101])
  for i = 1, 100 do t[i] = nil end
  show("len0", #t)
  -- Re-populate with interleaved hash keys and deletions
  for round = 1, 4 do
    for i = 1, 80 do
      t["k_" .. round .. "_" .. i] = i + round
      t[i] = i * round
    end
    for i = 1, 80, 2 do
      t["k_" .. round .. "_" .. i] = nil
    end
  end
  local hcnt = 0
  for k, v in pairs(t) do
    if type(k) == "string" then hcnt = hcnt + 1 end
  end
  show("rehash_hcnt", hcnt, #t, t[80])
end

-- 3. NaN, -0.0, float-as-int, large int64, and non-integer float keys
do
  local t = {}
  local nan = 0.0 / 0.0
  show("nan_read", t[nan], rawget(t, nan), t[opaque(nan)])
  show("nan_write_ok", err_ok(function() t[nan] = 1 end), err_ok(function() t[nan] = nil end))
  show("nil_write_ok", err_ok(function() t[nil] = 1 end), err_ok(function() t[nil] = nil end))

  t[-0.0] = "neg_zero"
  show("neg_zero", t[0], t[0.0], t[-0.0])
  t[1.0] = "one_f"
  t[2] = "two_i"
  show("float_int_keys", t[1], t[1.0], t[2.0], t[opaque(1.0)], t[opaque(2.0)])
  t[1.5] = "half"
  t[-5] = "neg5"
  t[-5.0] = "neg5_f"
  t[math.maxinteger] = "maxi"
  t[math.mininteger] = "mini"
  t[math.huge] = "inf"
  t[-math.huge] = "ninf"
  show("special_keys", t[1.5], t[-5], t[math.maxinteger], t[math.mininteger], t[math.huge], t[-math.huge])

  -- Float 2^63 cannot fit in int64, must not collide with maxinteger/mininteger
  local f63 = 9223372036854775808.0
  t[f63] = "two63"
  show("f63_key", t[f63], t[math.maxinteger], t[math.mininteger])
end

-- 4. Deletion and GC during pairs() iteration
do
  local t = {}
  for i = 1, 60 do t["item_" .. i] = i end
  local visited = 0
  local sum = 0
  for k, v in pairs(t) do
    visited = visited + 1
    sum = sum + v
    t[k] = nil
    if visited % 5 == 0 then collectgarbage() end
  end
  show("pairs_del_gc", visited, sum, next(t))
end

-- 5. next() edge cases
do
  local t = {10, 20, a = 1, b = 2}
  local k1, v1 = next(t)
  local cnt = 0
  local k = nil
  while true do
    local nk, nv = next(t, k)
    if nk == nil then break end
    cnt = cnt + 1
    k = nk
  end
  show("next_walk", cnt, k1 ~= nil, v1 ~= nil)
  show("next_bad_tbl", err_ok(next, 123), err_ok(next, "abc"), err_ok(next))
  show("next_invalid_key", err_ok(next, {a = 1}, "nonexistent"))
  show("rawget_bad_tbl", err_ok(rawget, 123, 1), err_ok(rawset, 123, 1, 2))
end

-- 6. table.move, insert, remove, sort, concat, pack, unpack edge cases
do
  local a = {1, 2, 3, 4, 5}
  table.move(a, 1, 3, 3)
  show("move_overlap_r", table.concat(a, ","))
  table.move(a, 3, 5, 1)
  show("move_overlap_l", table.concat(a, ","))
  local b = {}
  table.move({10, 20, 30}, 1, 3, 1, b)
  show("move_other", table.concat(b, ","))
  -- Empty move (e < f)
  table.move(a, 5, 2, 1)
  show("move_empty", table.concat(a, ","))
  -- Overflow guards in table.move
  show("move_overflow",
    err_ok(table.move, a, 0, math.maxinteger, 1),
    err_ok(table.move, a, 1, 10, math.maxinteger))

  -- table.insert / table.remove bounds and metamethods
  local log = {}
  local proxy = setmetatable({}, {
    __index = function(_, k) return log[k] end,
    __newindex = function(_, k, v) log[k] = v end,
    __len = function() return #log end,
  })
  table.insert(proxy, "a")
  table.insert(proxy, "c")
  table.insert(proxy, 2, "b")
  show("proxy_ins", table.concat(proxy, "-"), #proxy)
  show("proxy_rem", table.remove(proxy, 2), table.concat(proxy, "-"))

  -- table.remove on empty table
  local empty = {}
  show("rem_empty", table.remove(empty), #empty)
  show("rem_oob", err_ok(table.remove, {1, 2}, 4), err_ok(table.remove, {1, 2}, -1))

  -- table.sort with ties, reverse-sorted, large array, and bad comparator
  local ties = {}
  for i = 1, 150 do ties[i] = i % 7 end
  table.sort(ties)
  local sorted = true
  for i = 2, #ties do if ties[i - 1] > ties[i] then sorted = false end end
  show("sort_ties", sorted, ties[1], ties[#ties])

  local rev = {}
  for i = 1, 150 do rev[i] = 151 - i end
  table.sort(rev)
  show("sort_rev", rev[1], rev[75], rev[150])

  show("sort_bad_cmp", err_ok(table.sort, {1, 2, 3, 4, 5}, function(x, y) return true end))

  -- table.pack / unpack with nils
  local p = table.pack(nil, 10, nil, 20, nil)
  show("pack_n", p.n, select("#", table.unpack(p, 1, p.n)))
  local u1, u2, u3, u4, u5 = table.unpack(p, 1, p.n)
  show("unpack_nils", u1, u2, u3, u4, u5)
end
