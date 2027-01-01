local module = dofile("Rime/lua/contextual_pair.lua")
local directory = assert(arg[1], "temporary directory required")
rime_api = { get_user_data_dir = function() return directory end }
local clock = os.time
local now = 1000
os.time = function() return now end

local tsv_path = directory .. "/contextual_pair.tsv"
local tmp_path = tsv_path .. ".tmp"

local function clean_files()
    os.remove(tsv_path)
    os.remove(tmp_path)
end

local function read_all(path)
    local f = assert(io.open(path, "rb"))
    local data = f:read("*a")
    f:close()
    return data
end

local function setup(enabled, ints)
    ints = ints or {}
    local callback
    local ctx = {
        ascii = false,
        input = "",
        preedit = nil,
        props = {},
        get_option = function(self) return self.ascii end,
        set_property = function(self, k, v)
            self[k] = v
            self.props[k] = v
        end,
        get_property = function(self, k) return self.props[k] end,
        get_preedit = function(self) return self.preedit end,
        get_commit_text = function(self) return self.text end,
        commit_notifier = { connect = function(_, cb)
            callback = cb
            return { disconnect = function() callback = nil end }
        end }
    }
    local config = {
        get_bool = function() return enabled end,
        get_int = function(_, k)
            local suffix = k:match("^contextual_pair/(.+)$")
            return suffix and ints[suffix] or nil
        end
    }
    local env = { engine = { context = ctx, schema = { config = config } } }
    module.init(env)
    return env, function(text) ctx.text = text; if callback then callback(ctx) end end
end

local function cand(text, finish, kind)
    return { text = text, start = 0, _end = finish or 5, type = kind or "phrase" }
end

local function query(env, candidates)
    local result = {}
    yield = function(c) result[#result + 1] = c end
    local stream = { index = 0 }
    stream.iter = function(self)
        -- librime-lua returns both next(translation) and the translation object.
        return function(state)
            assert(state == stream, "missing Translation iterator state")
            state.index = state.index + 1
            return candidates[state.index]
        end, self
    end
    module.func(stream, env)
    assert(#result == #candidates, "lost or duplicated candidate")
    return result
end

-- 1. Core behavior: learning, priority signal, context isolation, timeout, non-Chinese, ASCII, disabled
clean_files()
local env, commit = setup(true)
local model, mold, partial = cand("模型"), cand("磨型"), cand("模", 2)
commit("部署"); commit("模型"); commit("。"); commit("部署")
assert(query(env, {mold, partial, model})[1] == model, "learned pair must lead")
assert(env.engine.context.contextual_pair_preferred == "模型", "P2C priority signal")
commit("研究")
assert(query(env, {mold, model})[1] == mold, "different context must keep order")
commit("部署"); now = now + 61
assert(query(env, {mold, model})[1] == mold, "expired context")
commit("部署"); commit("abc")
assert(query(env, {mold, model})[1] == mold, "non-Chinese must reset context")
commit("部署"); env.engine.context.ascii = true
assert(query(env, {mold, model})[1] == mold, "ASCII mode")
module.fini(env)

-- 2. Reload & 3-column compaction on fini
env, commit = setup(true)
local tsv_after_fini = read_all(tsv_path)
assert(tsv_after_fini == "研究\t部署\t1\n部署\t模型\t1\n部署\t研究\t1\n",
    "compaction must retain all three learned pairs in sorted order")
commit("部署")
local result = query(env, {mold, partial, model, cand("符号", 5, "punct")})
assert(result[1] == model and result[2] == partial and result[4].type == "punct",
    "reload, segment boundaries and special slots")
local many = {}
for i = 1, 50 do many[i] = cand("候选") end
query(env, many)
module.fini(env)

env, commit = setup(false)
assert(query(env, {mold, model})[1] == mold, "disabled mode")
module.fini(env)

-- 3. Legacy 2-column + CRLF + duplicate migration on init
clean_files()
do
    local f = assert(io.open(tsv_path, "wb"))
    f:write("部署\t模型\r\n")
    f:write("部署\t模型\t2\r\n")
    f:close()
end
env, commit = setup(true)
assert(env.counts["部署\t模型"] == 3, "legacy + 3-col counts must aggregate")
assert(env.entry_count == 1, "entry_count must count unique keys")
assert(read_all(tsv_path) == "部署\t模型\t3\n", "init must compact legacy/duplicate TSV")
module.fini(env)

-- 4. max_entries halving and eviction + compact_interval
clean_files()
env, commit = setup(true, { max_entries = 100, compact_interval = 4 })
for i = 1, 100 do
    -- Use valid CJK Unified Ideographs U+4E00..U+4E64 via utf8.char
    local cb = utf8.char(0x4e00 + i)
    local ct = utf8.char(0x4f00 + i)
    if i == 1 then
        -- Give entry 1 count=2 so it survives halving
        commit(cb); commit(ct); commit("。"); commit(cb); commit(ct); commit("。")
    else
        commit(cb); commit(ct); commit("。")
    end
end
assert(env.entry_count == 100, "should have 100 entries before overflow")
commit(utf8.char(0x4e00 + 101)); commit(utf8.char(0x4f00 + 101)); commit("。")
assert(env.entry_count == 1, "halving should drop count=1 entries and keep count>=2")
assert(env.counts[utf8.char(0x4e01) .. "\t" .. utf8.char(0x4f01)] == 1, "surviving count should be halved")
assert(env.pending_writes == 0, "compaction on overflow resets pending_writes")
module.fini(env)

-- 5. Cross-clause punctuation retention vs sentence-ending punctuation
clean_files()
env, commit = setup(true)
commit("部署"); commit("模型"); commit("。")
local clause_puncts = { "，", "、", "；", "：", ",", ";", ":" }
for _, p in ipairs(clause_puncts) do
    commit("部署")
    now = now + 10
    commit(p)
    assert(env.previous == "部署", "clause punct must keep previous: " .. p)
    assert(query(env, {mold, model})[1] == model, "clause punct must retain context: " .. p)
end
local sentence_puncts = { "。", "！", "？", ".", "!", "?" }
for _, p in ipairs(sentence_puncts) do
    commit("部署")
    commit(p)
    assert(env.previous == "", "sentence punct must clear previous: " .. p)
    assert(query(env, {mold, model})[1] == mold, "sentence punct must reset context: " .. p)
end
module.fini(env)

-- 6. In-composition confirmed prefix awareness
clean_files()
env, commit = setup(true)
commit("部署"); commit("模型"); commit("。")
commit("研究")
env.engine.context.preedit = { text = "部署，mo xing", sel_start = #"部署，" }
assert(query(env, {mold, model})[1] == model, "confirmed prefix should drive query")
assert(env.previous == "研究", "confirmed prefix must not overwrite env.previous")
env.engine.context.preedit = { text = "部署。mo xing", sel_start = #"部署。" }
assert(query(env, {mold, model})[1] == mold, "sentence-ending confirmed prefix must fall back")
env.engine.context.preedit = nil
module.fini(env)

-- 7. Long-context suffix fallback matching & learning
clean_files()
env, commit = setup(true)
commit("大语言模型"); commit("推理"); commit("。")
assert(env.counts["大语言模型\t推理"] == 1, "exact long context recorded")
assert(env.counts["模型\t推理"] == 1, "trailing 2-char suffix also recorded")
local tui_li, tui_li2 = cand("推理"), cand("推力")
commit("新模型")
assert(query(env, {tui_li2, tui_li})[1] == tui_li, "2-char suffix fallback matches unseen 3-char prefix")
-- Exact match (weight 4) must beat suffix match (weight <= 3)
module.fini(env)
clean_files()
env, commit = setup(true)
commit("好模型"); commit("推理"); commit("。")       -- records 好模型->推理 (1) and 模型->推理 (1)
commit("大语言模型"); commit("推力"); commit("。")   -- records 大语言模型->推力 (1) and 模型->推力 (1)
-- Add one more 模型->推理 via another prefix so suffix 模型->推理 has count=2 (score 2*1.5=3.0)
commit("旧模型"); commit("推理"); commit("。")
commit("大语言模型")
-- 推力 has exact=1*4 + suffix2=1*1.5 = 5.5; 推理 has exact=0 + suffix2=2*1.5 = 3.0
assert(query(env, {tui_li, tui_li2})[1] == tui_li2, "exact match must outrank suffix-only match")
module.fini(env)

-- Stop the translation at the first page, as librime does on early selection.
clean_files()
env, commit = setup(true)
local homophones = {cand("富豪"), cand("符号"), cand("负号")}
env.engine.context.input = "fuhao"
local page = coroutine.create(function()
    local stream = {iter = function()
        local i = 0
        return function() i = i + 1; return homophones[i] end
    end}
    yield = coroutine.yield
    module.func(stream, env)
end)
assert(coroutine.resume(page))
assert(coroutine.resume(page))
commit("符号")
commit("。")
query(env, homophones)
commit("符号")
commit("。")
assert(query(env, homophones)[1].text == "符号")
assert(env.engine.context.contextual_pair_preferred == "符号")
module.fini(env)

-- 8. Recent manual correction boost (r >= 2, ring buffer max 6, deterministic tie)
clean_files()
env, commit = setup(true)
local moxing1, moxing2, moxing3 = cand("磨型"), cand("模型"), cand("魔性")
env.engine.context.input = "moxing"
assert(query(env, {moxing1, moxing2, moxing3})[1] == moxing1)
commit("模型"); commit("。") -- correction 1
env.engine.context.input = "moxing"
assert(query(env, {moxing1, moxing2, moxing3})[1] == moxing1, "single correction must not boost yet")
commit("模型"); commit("。") -- correction 2 -> count=2 >= 2 -> score = 5.0
env.engine.context.input = "moxing"
assert(query(env, {moxing1, moxing2, moxing3})[1] == moxing2, "two corrections must promote candidate")
assert(env.engine.context.contextual_pair_preferred == "模型", "correction promotion sets P2C signal")
-- Push 6 different corrections to evict old entries from ring buffer of size 6
for i = 1, 6 do
    env.engine.context.input = "moxing"
    query(env, {moxing1, moxing2, moxing3})
    commit(i % 2 == 0 and "魔性" or "末行"); commit("。")
end
-- Ring buffer now has 3x 末行, 3x 魔性, and 0x 模型; 魔性 (rank 3) and 末行 not in candidates -> 魔性 leads
env.engine.context.input = "moxing"
assert(query(env, {moxing1, moxing2, moxing3})[1] == moxing3, "ring buffer evicts older corrections")
module.fini(env)

-- 9. P2C commit handoff via p2c_last_commit_seq / p2c_last_commit
clean_files()
env, commit = setup(true)
commit("部署"); commit("模型"); commit("。")
env.engine.context.props["p2c_last_commit_seq"] = "1"
env.engine.context.props["p2c_last_commit"] = "部署"
assert(query(env, {mold, model})[1] == model, "M.func syncs P2C commit as context")
assert(env.previous == "部署", "P2C handoff updates env.previous")
-- Repeated query with same seq must not re-record
env.engine.context.props["p2c_last_commit_seq"] = "2"
env.engine.context.props["p2c_last_commit"] = "模型"
commit("训练")
assert(env.counts["部署\t模型"] == 2, "commit_notifier syncs P2C commit and records pair")
assert(env.counts["模型\t训练"] == 1, "subsequent normal commit pairs with P2C commit")
module.fini(env)

clean_files()
os.time = clock
print("contextual_pair: all tests passed")
