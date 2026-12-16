#include "brasslua/runtime.h"
#include "no_error_dialogs.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define popen _popen
#define pclose _pclose
#endif

namespace {

using namespace brasslua;

struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) noexcept : state(seed + 0x9E3779B97F4A7C15ULL) {}
    uint64_t next() noexcept {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    int64_t range(int64_t lo, int64_t hi) noexcept {
        return lo + static_cast<int64_t>(next() % static_cast<uint64_t>(hi - lo + 1));
    }
    bool coin(int pct = 50) noexcept { return range(0, 99) < pct; }
    template <typename T>
    const T& pick(const std::vector<T>& v) noexcept {
        return v[next() % v.size()];
    }
};

struct RunOut {
    bool ok = false;
    std::string stdout_text;
    std::string err;
};

RunOut runBrassLuaTier(std::string_view code, ExecutionTier tier) {
    auto& rt = RuntimeState::current();
    rt.reset();
    RunOut out;
    rt.setOutputCallback([&](std::string_view s) { out.stdout_text.append(s); });
    ExecutionOptions opts;
    opts.tier = tier;
    opts.source_name = "=fuzz";
    ExecutionResult res = evalLuaSource(code, opts);
    rt.setOutputCallback(nullptr);
    out.ok = res.success;
    out.err = res.error_message;
    return out;
}

bool hasLua54() {
#if defined(_WIN32)
    return std::system("where lua5.4 >NUL 2>NUL") == 0;
#else
    return std::system("command -v lua5.4 >/dev/null 2>&1") == 0;
#endif
}

std::string runCommandStdout(const std::string& cmd) {
    std::string out;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return {};
    char buf[1024];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) {
        out.append(buf);
    }
    pclose(pipe);
    return out;
}

// Runs a batch of Lua chunks in a single lua5.4 process, returning each chunk's
// captured print() output and success flag.
std::vector<RunOut> runLua54Batch(const std::vector<std::string>& scripts) {
    std::vector<RunOut> results(scripts.size());
    if (scripts.empty()) return results;

    auto tmp_dir = std::filesystem::temp_directory_path();
    std::string driver_path = (tmp_dir / "brasslua_fuzz_driver.lua").string();
    std::vector<std::string> case_paths;
    case_paths.reserve(scripts.size());
    for (size_t i = 0; i < scripts.size(); ++i) {
        std::string p = (tmp_dir / ("brasslua_fuzz_case_" + std::to_string(i) + ".lua")).string();
        std::ofstream ofs(p, std::ios::binary);
        ofs.write(scripts[i].data(), static_cast<std::streamsize>(scripts[i].size()));
        case_paths.push_back(p);
    }

    {
        std::ofstream drv(driver_path, std::ios::binary);
        drv << R"LUA(
local orig_print = print
local orig_write = io.write
local files = {
)LUA";
        for (const auto& p : case_paths) {
            drv << "  [===[" << p << "]===],\n";
        }
        drv << R"LUA(
}
for idx, path in ipairs(files) do
  local buf = {}
  local env = setmetatable({}, { __index = _G })
  env._G = env
  env.print = function(...)
    local t = table.pack(...)
    local parts = {}
    for i = 1, t.n do parts[i] = tostring(t[i]) end
    buf[#buf + 1] = table.concat(parts, "\t") .. "\n"
  end
  env.io = setmetatable({
    write = function(...)
      local t = table.pack(...)
      for i = 1, t.n do
        local v = t[i]
        if type(v) == "number" and math.type(v) == "float" then
          buf[#buf + 1] = string.format("%.14g", v)
        else
          buf[#buf + 1] = tostring(v)
        end
      end
      return io.stdout
    end
  }, { __index = io })
  local fn, lerr = loadfile(path, "t", env)
  local ok, rerr
  if fn then
    ok, rerr = pcall(fn)
  else
    ok, rerr = false, lerr
  end
  local out = table.concat(buf)
  orig_write(string.format("@@CASE %d %s %d\n", idx, ok and "OK" or "ERR", #out))
  orig_write(out)
  if not ok then
    orig_write("@@ERR " .. tostring(rerr) .. "\n")
  end
end
)LUA";
    }

    std::string raw = runCommandStdout("lua5.4 " + driver_path);
    std::remove(driver_path.c_str());
    for (const auto& p : case_paths) std::remove(p.c_str());

    size_t pos = 0;
    for (size_t i = 0; i < scripts.size(); ++i) {
        size_t hdr = raw.find("@@CASE ", pos);
        if (hdr == std::string::npos) break;
        size_t nl = raw.find('\n', hdr);
        if (nl == std::string::npos) break;
        std::istringstream iss(raw.substr(hdr + 7, nl - (hdr + 7)));
        size_t idx = 0;
        std::string status;
        size_t len = 0;
        iss >> idx >> status >> len;
        pos = nl + 1;
        if (idx >= 1 && idx <= scripts.size() && pos + len <= raw.size()) {
            results[idx - 1].ok = (status == "OK");
            results[idx - 1].stdout_text = raw.substr(pos, len);
            pos += len;
            if (status == "ERR" && raw.compare(pos, 6, "@@ERR ") == 0) {
                size_t enl = raw.find('\n', pos);
                if (enl != std::string::npos) {
                    results[idx - 1].err = raw.substr(pos + 6, enl - (pos + 6));
                    pos = enl + 1;
                }
            }
        }
    }
    return results;
}

// ---- Randomized Lua 5.4 Program Generators (6 families) ----

std::string genArithLoopProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    os << "local function opaque(x) return select(1, x) end\n";
    os << "local acc_i = " << r.range(-1000, 1000) << "\n";
    os << "local acc_f = " << r.range(-50, 50) << ".5\n";
    os << "local bits = " << r.range(1, 0xFFFFFF) << "\n";
    int n_iter = static_cast<int>(r.range(1100, 1400)); // triggers OSR + Tier-2
    os << "local vals = { 1, -7, 0, 2.5, -0.0, '12', '3.5', math.maxinteger, math.mininteger }\n";
    os << "for i = 1, " << n_iter << " do\n";
    const std::vector<std::string> iops = {"+", "-", "*", "//", "%"};
    const std::vector<std::string> bops = {"&", "|", "~"};
    for (int k = 0; k < 4; ++k) {
        std::string op = r.pick(iops);
        int64_t rhs = r.range(1, 31);
        if (op == "//" || op == "%") {
            if (r.coin()) rhs = -rhs;
            os << "  acc_i = (acc_i " << op << " (" << rhs << ")) + (i % 7)\n";
        } else if (op == "*") {
            os << "  acc_i = (acc_i % 100003) * " << rhs << " + i\n";
        } else {
            os << "  acc_i = acc_i " << op << " " << rhs << "\n";
        }
        std::string bop = r.pick(bops);
        int64_t sh = r.range(-8, 12);
        os << "  bits = (bits " << bop << " (i << " << sh << ")) ~ (i >> " << r.range(-4, 8) << ")\n";
    }
    os << "  acc_f = acc_f + (i * 0.25) - (i / 8)\n";
    os << "  if i == 1050 then\n";
    os << "    local v = opaque(vals[(i % #vals) + 1])\n";
    os << "    if type(v) ~= 'string' then\n";
    os << "      acc_f = acc_f + (v == v and 1.0 or 0.0)\n";
    os << "    end\n";
    os << "  end\n";
    os << "end\n";
    os << "local ok1 = pcall(function() return 1 // 0 end)\n";
    os << "local ok2 = pcall(function() return 1.5 & 1 end)\n";
    os << "print(acc_i, math.type(acc_i), string.format('%.6f', acc_f), bits, ok1, ok2)\n";
    return os.str();
}

std::string genTableStressProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    os << "local function opaque(x) return select(1, x) end\n";
    os << "local t = {}\n";
    int sparse_k = static_cast<int>(r.range(4100, 4600));
    int dense_n = static_cast<int>(r.range(120, 260));
    os << "t[opaque(" << sparse_k << ")] = 'sp'\n";
    os << "for i = 1, " << dense_n << " do\n";
    os << "  t[i] = (i * " << r.range(3, 19) << ") % 97\n";
    os << "  t['k' .. (i % 40)] = i\n";
    os << "end\n";
    os << "for i = 1, " << dense_n << ", " << r.range(3, 7) << " do\n";
    os << "  t['k' .. (i % 40)] = nil\n";
    os << "end\n";
    os << "local psum, pcnt = 0, 0\n";
    os << "for k, v in pairs(t) do\n";
    os << "  pcnt = pcnt + 1\n";
    os << "  if type(v) == 'number' then psum = psum + v end\n";
    os << "  if type(k) == 'string' and pcnt % 4 == 0 then t[k] = nil; collectgarbage('step') end\n";
    os << "end\n";
    os << "local arr = {}\n";
    os << "for i = 1, " << dense_n << " do arr[i] = t[i] end\n";
    os << "table.sort(arr)\n";
    os << "table.insert(arr, " << r.range(1, 20) << ", -99)\n";
    os << "local rem = table.remove(arr, " << r.range(1, 20) << ")\n";
    os << "table.move(arr, 1, 10, 5)\n";
    os << "local nan = 0.0 / 0.0\n";
    os << "print(t[" << sparse_k << "], t[nan], pcnt, psum, #arr, rem, arr[1], arr[10], arr[#arr])\n";
    return os.str();
}

std::string genClosureVarargProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    int base = static_cast<int>(r.range(1, 50));
    int n_fns = static_cast<int>(r.range(6, 14));
    os << "local shared = " << base << "\n";
    os << "local fns = {}\n";
    os << "for i = 1, " << n_fns << " do\n";
    os << "  local cap = i * " << r.range(2, 9) << "\n";
    os << "  fns[i] = function(d, ...)\n";
    os << "    shared = shared + d\n";
    os << "    cap = cap + select('#', ...)\n";
    os << "    return shared, cap, ...\n";
    os << "  end\n";
    os << "end\n";
    os << "local function mgen(k) return k, k + 1, k + 2 end\n";
    os << "local function fwd(a, ...) return a, select('#', ...), ... end\n";
    os << "local tot = 0\n";
    os << "for i = 1, " << n_fns << " do\n";
    os << "  local a, b, c, d, e = fns[i](i, mgen(i * 3))\n";
    os << "  tot = tot + a + b + (c or 0) + (d or 0) + (e or 0)\n";
    os << "end\n";
    os << "local p = table.pack(fwd(10, nil, mgen(" << r.range(5, 20) << ")))\n";
    os << "local x, arr = 1, { 10, 20, 30 }\n";
    os << "x, arr[x] = 2, " << r.range(50, 99) << "\n";
    os << "local function make_big()\n";
    os << "  local r = {}\n";
    os << "  for i = 1, 20 do r[i] = { v = i + " << base << " } end\n";
    os << "  return table.unpack(r)\n";
    os << "end\n";
    os << "local function eat(...)\n";
    os << "  collectgarbage()\n";
    os << "  local s = 0\n";
    os << "  for i = 1, select('#', ...) do s = s + select(i, ...).v end\n";
    os << "  return s\n";
    os << "end\n";
    os << "print(tot, shared, p.n, p[1], p[2], p[3], p[5], x, arr[1], arr[2], eat(make_big()))\n";
    return os.str();
}

std::string genMetatableCloseProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    int switch1 = static_cast<int>(r.range(1050, 1200));
    int switch2 = static_cast<int>(r.range(1300, 1450));
    os << "local mt = {}\n";
    os << "local obj = setmetatable({ a = " << r.range(1, 20) << " }, mt)\n";
    os << "local sum = 0\n";
    os << "for i = 1, 1600 do\n";
    os << "  if i == " << switch1 << " then mt.__index = { b = " << r.range(2, 9) << " } end\n";
    os << "  if i == " << switch2 << " then mt.__index = function(s, k) return k == 'b' and (s.a + 3) or nil end end\n";
    os << "  sum = sum + (obj.b or 0)\n";
    os << "end\n";
    os << "local M = {}\n";
    os << "local function mk(v) return setmetatable({ v = v }, M) end\n";
    os << "M.__add = function(x, y) return mk((type(x)=='table' and x.v or x) + (type(y)=='table' and y.v or y)) end\n";
    os << "M.__sub = function(x, y) return mk((type(x)=='table' and x.v or x) - (type(y)=='table' and y.v or y)) end\n";
    os << "M.__lt  = function(x, y) return x.v < y.v end\n";
    os << "M.__len = function(x) return 'L' .. x.v end\n";
    os << "local x, y = mk(" << r.range(10, 40) << "), mk(" << r.range(10, 40) << ")\n";
    os << "local clog = {}\n";
    os << "local function cl(tag) return setmetatable({}, { __close = function(_, e) clog[#clog+1] = tag .. (e and '!' or '') end }) end\n";
    os << "if " << (r.coin() ? "true" : "false") << " then local _ <close> = cl('if') end\n";
    os << "for i = 1, 3 do local _ <close> = cl('f' .. i); if i == 2 then break end end\n";
    os << "pcall(function() local _ <close> = cl('p1'); local _ <close> = cl('p2'); error('e', 0) end)\n";
    os << "print(sum, (x + y).v, (x - 5).v, x <= y, y <= x, #x, table.concat(clog, ','))\n";
    return os.str();
}

std::string genCoroutineGcProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    int steps = static_cast<int>(r.range(4, 10));
    int mult = static_cast<int>(r.range(2, 7));
    os << "local up = " << r.range(1, 30) << "\n";
    os << "local co = coroutine.create(function(start)\n";
    os << "  local acc = start\n";
    os << "  for i = 1, " << steps << " do\n";
    os << "    local box = { k = acc + i }\n";
    os << "    up = up + i\n";
    os << "    local delta = coroutine.yield(box.k, up)\n";
    os << "    acc = acc + delta * " << mult << "\n";
    os << "  end\n";
    os << "  return acc, up\n";
    os << "end)\n";
    os << "local out = {}\n";
    os << "local cur = " << r.range(1, 10) << "\n";
    os << "while coroutine.status(co) ~= 'dead' do\n";
    os << "  local ok, a, b = coroutine.resume(co, cur)\n";
    os << "  out[#out + 1] = tostring(ok) .. ':' .. tostring(a) .. ':' .. tostring(b)\n";
    os << "  for j = 1, 40 do local _ = { j, 's' .. j } end\n";
    os << "  collectgarbage('step')\n";
    os << "  cur = cur + 1\n";
    os << "end\n";
    os << "local err_sum = 0\n";
    os << "for i = 1, 1100 do\n";
    os << "  if i % 200 == 0 then\n";
    os << "    local ok, e = xpcall(function() error(i) end, function(x) return x * 2 end)\n";
    os << "    if not ok then err_sum = err_sum + e end\n";
    os << "  end\n";
    os << "end\n";
    os << "print(table.concat(out, ';'), coroutine.status(co), err_sum)\n";
    return os.str();
}

std::string genPatternPackProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    std::string subj;
    const char* alpha = "abcXYZ012345()[] _-";
    size_t alen = std::char_traits<char>::length(alpha);
    int slen = static_cast<int>(r.range(24, 48));
    for (int i = 0; i < slen; ++i) subj.push_back(alpha[r.next() % alen]);
    // Wrap balanced parens around a slice
    subj += " (a(b)c) key=123 val=456";
    os << "local s = [===[" << subj << "]===]\n";
    os << "local ws = {}\n";
    os << "for w in s:gmatch('%f[%a]%a+') do ws[#ws + 1] = w end\n";
    os << "local kvs = {}\n";
    os << "for k, v in s:gmatch('(%a+)=(%d+)') do kvs[#kvs + 1] = k .. ':' .. v end\n";
    os << "local bal = s:match('%b()')\n";
    os << "local gs1, n1 = s:gsub('(%d+)', function(d) return tostring(tonumber(d) + 1) end)\n";
    os << "local gs2, n2 = s:gsub('[abc]', { a = 'A', b = false })\n";
    int64_t iv = r.range(-100000, 100000);
    int64_t uv = r.range(0, 65535);
    os << "local pk = string.pack('<i4Hdz', " << iv << ", " << uv << ", 3.25, 'ok')\n";
    os << "local u1, u2, u3, u4, upos = string.unpack('<i4Hdz', pk)\n";
    os << "local fm = string.format('%+08d|%#x|%.2f', " << iv << ", " << uv << ", 3.25)\n";
    os << "print(#ws, table.concat(kvs, ','), bal, n1, #gs1, n2, #gs2, u1, u2, u3, u4, upos, fm)\n";
    return os.str();
}

std::string genExprTree(Rng& r, int depth) {
    static const std::vector<std::string> leaves = {
        "0", "1", "-1", "7", "-13", "42",
        "0.0", "-0.0", "1.5", "-2.25",
        "(1 << 52)", "((1 << 55) + 7)", "math.maxinteger", "math.mininteger",
        "'3'", "'2.5'", "'abc'", "''",
        "true", "false", "nil",
        "v1", "v2", "v3"
    };
    if (depth <= 0 || r.coin(25)) {
        return r.pick(leaves);
    }
    int kind = static_cast<int>(r.range(0, 9));
    if (kind == 0) {
        static const std::vector<std::string> uops = {"-", "~", "not ", "#"};
        return "(" + r.pick(uops) + "(" + genExprTree(r, depth - 1) + "))";
    }
    static const std::vector<std::string> bops = {
        "+", "-", "*", "/", "//", "%",
        "&", "|", "~", "<<", ">>",
        "..", "==", "~=", "<", "<=", ">", ">=",
        "and", "or"
    };
    std::string lhs = genExprTree(r, depth - 1);
    std::string rhs = genExprTree(r, depth - 1);
    return "(" + lhs + " " + r.pick(bops) + " " + rhs + ")";
}

std::string genRandomExprProgram(uint64_t seed) {
    Rng r(seed);
    std::ostringstream os;
    os << "local function opaque(x) return select(1, x) end\n";
    os << "local function fmt(v)\n";
    os << "  if type(v) == 'number' then\n";
    os << "    if v ~= v then return 'nan' end\n";
    os << "    if math.type(v) == 'float' then return 'f:' .. string.format('%.6g', v == 0 and 0.0 or v) end\n";
    os << "    return 'i:' .. tostring(v)\n";
    os << "  end\n";
    os << "  return type(v) .. ':' .. tostring(v)\n";
    os << "end\n";
    os << "local v1 = opaque(" << r.range(-50, 50) << ")\n";
    os << "local v2 = opaque(" << r.range(-10, 10) << ".5)\n";
    os << "local v3 = opaque('12')\n";
    os << "local out = {}\n";
    for (int i = 0; i < 10; ++i) {
        std::string expr = genExprTree(r, 3);
        os << "do\n";
        os << "  local function f" << i << "() return " << expr << " end\n";
        os << "  local ok, res = pcall(f" << i << ")\n";
        os << "  out[#out + 1] = ok and fmt(res) or 'ERR'\n";
        os << "end\n";
    }
    // Also exercise one expression inside a hot loop (triggers OSR + Tier-2)
    std::string hot_expr = genExprTree(r, 2);
    os << "local hot_ok, hot_err = 0, 0\n";
    os << "local function hot_step(i)\n";
    os << "  v1 = (i % 11) - 5\n";
    os << "  return " << hot_expr << "\n";
    os << "end\n";
    os << "for i = 1, 1100 do\n";
    os << "  local ok = pcall(hot_step, i)\n";
    os << "  if ok then hot_ok = hot_ok + 1 else hot_err = hot_err + 1 end\n";
    os << "end\n";
    os << "print(table.concat(out, ' | '), hot_ok, hot_err)\n";
    return os.str();
}

std::string generateProgram(uint64_t seed) {
    switch (seed % 7) {
        case 0: return genArithLoopProgram(seed);
        case 1: return genTableStressProgram(seed);
        case 2: return genClosureVarargProgram(seed);
        case 3: return genMetatableCloseProgram(seed);
        case 4: return genCoroutineGcProgram(seed);
        case 5: return genPatternPackProgram(seed);
        default: return genRandomExprProgram(seed);
    }
}

bool checkObjectMagic(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    unsigned char m[4] = {0, 0, 0, 0};
    in.read(reinterpret_cast<char*>(m), 4);
    if (!in.good()) return false;
#if defined(_WIN32)
    return (m[0] == 0x64 && m[1] == 0x86) || (m[0] == 0x64 && m[1] == 0xAA);
#elif defined(__APPLE__)
    return m[0] == 0xCF && m[1] == 0xFA && m[2] == 0xED && m[3] == 0xFE;
#else
    return m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F';
#endif
}

} // namespace

int main() {
    brasslua::tests::disableErrorDialogs();
    int failures = 0;
    const bool use_lua54 = hasLua54();
    if (!use_lua54) {
        std::cerr << "[WARN] lua5.4 not on PATH; running cross-tier differential checks only\n";
    }

    // 1. Cross-tier + lua5.4 differential check on every tests/lua/*.lua script
    {
        const std::filesystem::path case_dir = std::filesystem::path(BRASSLUA_TEST_DIR) / "lua";
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(case_dir)) {
            if (entry.path().extension() == ".lua") files.push_back(entry.path());
        }
        std::sort(files.begin(), files.end());

        std::vector<std::string> sources;
        sources.reserve(files.size());
        for (const auto& p : files) {
            std::ifstream ifs(p, std::ios::binary);
            sources.emplace_back((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        }
        for (size_t i = 0; i < files.size(); ++i) {
            const std::string name = files[i].filename().string();
            RunOut r_interp = runBrassLuaTier(sources[i], ExecutionTier::Interpreter);
            RunOut r_base = runBrassLuaTier(sources[i], ExecutionTier::Baseline);
            RunOut r_auto = runBrassLuaTier(sources[i], ExecutionTier::Auto);

            if (!r_interp.ok || !r_base.ok || !r_auto.ok) {
                std::cerr << "[FAIL] script '" << name << "' errored: interp=" << r_interp.ok
                          << " (" << r_interp.err << "), baseline=" << r_base.ok << " (" << r_base.err
                          << "), auto=" << r_auto.ok << " (" << r_auto.err << ")\n";
                ++failures;
                continue;
            }
            if (r_interp.stdout_text != r_base.stdout_text || r_interp.stdout_text != r_auto.stdout_text) {
                std::cerr << "[FAIL] cross-tier mismatch in '" << name << "'\n"
                          << "  interp:\n" << r_interp.stdout_text
                          << "  baseline:\n" << r_base.stdout_text
                          << "  auto:\n" << r_auto.stdout_text;
                ++failures;
                continue;
            }
            if (use_lua54) {
                std::string expected = runCommandStdout("lua5.4 \"" + files[i].string() + "\"");
                if (r_auto.stdout_text != expected) {
                    std::cerr << "[FAIL] lua5.4 oracle mismatch in '" << name << "'\n"
                              << "  expected (lua5.4):\n" << expected
                              << "  actual (brasslua):\n" << r_auto.stdout_text;
                    ++failures;
                }
            }
        }
        std::cout << "[INFO] Verified " << files.size() << " tests/lua/*.lua scripts across 3 tiers"
                  << (use_lua54 ? " + lua5.4" : "") << ".\n";
    }

    // 2. Seeded randomized differential fuzzer (112 programs = 16 per family across 7 families)
    {
        constexpr size_t kNumSeeds = 112;
        std::vector<std::string> progs;
        progs.reserve(kNumSeeds);
        for (size_t s = 0; s < kNumSeeds; ++s) {
            progs.push_back(generateProgram(1000 + s));
        }
        std::vector<RunOut> refs = use_lua54 ? runLua54Batch(progs) : std::vector<RunOut>{};

        for (size_t s = 0; s < kNumSeeds; ++s) {
            RunOut r_interp = runBrassLuaTier(progs[s], ExecutionTier::Interpreter);
            RunOut r_base = runBrassLuaTier(progs[s], ExecutionTier::Baseline);
            RunOut r_auto = runBrassLuaTier(progs[s], ExecutionTier::Auto);

            bool ok = r_interp.ok && r_base.ok && r_auto.ok &&
                      r_interp.stdout_text == r_base.stdout_text &&
                      r_interp.stdout_text == r_auto.stdout_text;
            if (use_lua54) {
                ok = ok && refs[s].ok && r_auto.stdout_text == refs[s].stdout_text;
            }
            if (!ok) {
                std::cerr << "[FAIL] fuzz seed " << (1000 + s) << " (family " << ((1000 + s) % 7) << "):\n";
                if (use_lua54) {
                    std::cerr << "  lua5.4 (ok=" << refs[s].ok << ", err=" << refs[s].err << "): "
                              << refs[s].stdout_text;
                }
                std::cerr << "  interp   (ok=" << r_interp.ok << ", err=" << r_interp.err << "): "
                          << r_interp.stdout_text;
                std::cerr << "  baseline (ok=" << r_base.ok << ", err=" << r_base.err << "): "
                          << r_base.stdout_text;
                std::cerr << "  auto     (ok=" << r_auto.ok << ", err=" << r_auto.err << "): "
                          << r_auto.stdout_text;
                std::cerr << "--- source ---\n" << progs[s] << "--------------\n";
                ++failures;
                if (failures >= 10) break;
            }
        }
        std::cout << "[INFO] Completed " << kNumSeeds << " seeded differential fuzz programs across 3 tiers"
                  << (use_lua54 ? " + lua5.4" : "") << ".\n";
    }

    // 3. AOT object emission fuzz (one per family, -O0 and -O3)
    {
        std::string obj_path = (std::filesystem::temp_directory_path() / "brasslua_fuzz_aot.o").string();
        for (uint64_t fam = 0; fam < 7; ++fam) {
            std::string src = generateProgram(2000 + fam);
            for (bool opt : {false, true}) {
                ExecutionOptions opts;
                opts.optimize = opt;
                opts.source_name = "=aot_fuzz";
                RuntimeState::current().reset();
                bool ok = compileLuaToObjectFile(src, obj_path, opts);
                if (!ok || !checkObjectMagic(obj_path)) {
                    std::cerr << "[FAIL] AOT object emission failed for family " << fam
                              << " opt=" << opt << "\n";
                    ++failures;
                }
                std::remove(obj_path.c_str());
            }
        }
        std::cout << "[INFO] Verified AOT object emission across all 7 program families (O0 + Opt).\n";
    }

    // 4. Lexer / parser malformed-input resilience fuzz (must reject cleanly, never crash/UB)
    {
        static const std::vector<std::string> bad_chunks = {
            "local x = 'unterminated",
            "local x = [[unterminated long string",
            "local x = [===[mismatch]==]",
            "local x = \"bad \\xZZ escape\"",
            "local x = \"bad \\u{80000000} unicode\"",
            "local x = 0x",
            "local x = 1e+",
            "function (a, b",
            "for i = 1, 2, 3, 4 do end",
            "if true then else else end",
            "local a <bogus> = 1",
            "return 1 local x = 2",
            "(((((((((((((((((((()",
            "local t = { [1] = ",
            "a + * b",
            "::lbl:: ::lbl::",
            "goto missing_label",
            "break",
        };
        for (const auto& bad : bad_chunks) {
            RunOut r = runBrassLuaTier(bad, ExecutionTier::Interpreter);
            if (r.ok) {
                std::cerr << "[FAIL] malformed chunk unexpectedly succeeded: " << bad << "\n";
                ++failures;
            }
        }
        // Deterministic random token soup (40 chunks)
        static const std::vector<std::string> toks = {
            "local", "function", "end", "if", "then", "else", "for", "in", "do",
            "while", "repeat", "until", "return", "break", "goto", "::a::",
            "x", "y", "1", "0x1p2", "'s'", "\"\\n\"", "[[q]]",
            "(", ")", "{", "}", "[", "]", ",", ";", ".", "..", "...",
            "+", "-", "*", "/", "//", "%", "^", "#", "&", "|", "~", "<<", ">>",
            "==", "~=", "<", "<=", ">", ">=", "=", "<close>", "<const>"
        };
        Rng r(0xF00DBABEULL);
        for (int c = 0; c < 40; ++c) {
            std::string soup;
            int n = static_cast<int>(r.range(3, 25));
            for (int k = 0; k < n; ++k) {
                if (k > 0) soup.push_back(' ');
                soup += r.pick(toks);
            }
            (void)runBrassLuaTier(soup, ExecutionTier::Interpreter);
        }
        std::cout << "[INFO] Verified lexer/parser resilience on malformed & random token-soup inputs.\n";
    }

    if (failures == 0) {
        std::cout << "[PASS] All brasslua differential & fuzz tests passed!\n";
        return 0;
    }
    std::cerr << "[FAIL] " << failures << " differential/fuzz failure(s).\n";
    return 1;
}
