-- 按上一次完整上屏的中文片段学习搭配；在真实候选流内排序。
local M = {}

local CLAUSE_PUNCT = {
    ["，"] = true, ["、"] = true, ["；"] = true, ["："] = true,
    [","] = true, [";"] = true, [":"] = true,
}

local SUFFIX_WEIGHTS = {
    { 4, 3.0 },
    { 3, 2.0 },
    { 2, 1.5 },
    { 1, 0.5 },
}

local function is_chinese_cp(c)
    return (c >= 0x3400 and c <= 0x9fff) or (c >= 0x20000 and c <= 0x323af)
end

local function chinese(text)
    if not text or text == "" then return false end
    local ok, len = pcall(utf8.len, text)
    if not ok or not len or len == 0 or len > 32 then return false end
    for _, c in utf8.codes(text) do
        if not is_chinese_cp(c) then return false end
    end
    return true
end

local function utf8_tail(text, n)
    if not text or text == "" or n <= 0 then return nil end
    local ok, pos = pcall(utf8.offset, text, -n)
    if not ok or not pos then return nil end
    return string.sub(text, pos)
end

local function clamp(val, default_val, min_val, max_val)
    local n = val or default_val
    return math.max(min_val, math.min(max_val, n))
end

local function key(before, text) return before .. "\t" .. text end

local function compact(env)
    if not env.path then return end
    local keys = {}
    for k, v in pairs(env.counts) do
        if v > 0 then keys[#keys + 1] = k end
    end
    table.sort(keys)
    local tmp = env.path .. ".tmp"
    local out = io.open(tmp, "wb")
    if out then
        for _, k in ipairs(keys) do
            out:write(k, "\t", tostring(env.counts[k]), "\n")
        end
        out:close()
        os.remove(env.path)
        local ok = os.rename(tmp, env.path)
        if ok then
            env.pending_writes = 0
            return
        end
        os.remove(tmp)
    end
    local direct = io.open(env.path, "wb")
    if direct then
        for _, k in ipairs(keys) do
            direct:write(k, "\t", tostring(env.counts[k]), "\n")
        end
        direct:close()
        env.pending_writes = 0
    end
end

local function enforce_max_entries(env)
    if env.entry_count <= env.max_entries then return false end
    while env.entry_count > env.max_entries do
        local next_counts = {}
        local count = 0
        for k, v in pairs(env.counts) do
            local halved = math.floor(v / 2)
            if halved > 0 then
                next_counts[k] = halved
                count = count + 1
            end
        end
        env.counts = next_counts
        env.entry_count = count
    end
    compact(env)
    return true
end

local function add_pair(env, before, text)
    if not before or before == "" or not chinese(before) or not chinese(text) then
        return
    end
    local k = key(before, text)
    if not env.counts[k] then
        env.entry_count = env.entry_count + 1
    end
    env.counts[k] = math.min(1000000, (env.counts[k] or 0) + 1)
    if enforce_max_entries(env) then return end
    local out = io.open(env.path, "ab")
    if out then
        out:write(k, "\t1\n")
        out:close()
    end
    env.pending_writes = env.pending_writes + 1
    if env.pending_writes >= env.compact_interval then
        compact(env)
    end
end

local function record_pair(env, prev, text)
    if not prev or prev == "" or not chinese(prev) or not chinese(text) then
        return
    end
    add_pair(env, prev, text)
    local len = utf8.len(prev)
    if len and len > 2 then
        local tail2 = utf8_tail(prev, 2)
        if tail2 and chinese(tail2) then
            add_pair(env, tail2, text)
        end
    end
end

local function sync_p2c_commit(ctx, env)
    if not ctx or not ctx.get_property then return end
    local ok, seq = pcall(ctx.get_property, ctx, "p2c_last_commit_seq")
    if not ok or not seq or seq == "" or seq == env.last_p2c_seq then
        return
    end
    local ok_text, text = pcall(ctx.get_property, ctx, "p2c_last_commit")
    text = (ok_text and type(text) == "string") and text or ""
    env.last_p2c_seq = seq
    local now = os.time()
    if chinese(text) and env.previous ~= "" and now - env.last_commit <= env.timeout then
        record_pair(env, env.previous, text)
    end
    env.previous = chinese(text) and text or ""
    env.last_commit = now
end

local function trailing_chinese_from_prefix(prefix)
    if not prefix or prefix == "" then return nil end
    local ok = pcall(utf8.len, prefix)
    if not ok then return nil end
    local cps = {}
    for _, c in utf8.codes(prefix) do
        cps[#cps + 1] = c
    end
    local end_idx = #cps
    while end_idx > 0 do
        local ch = utf8.char(cps[end_idx])
        if CLAUSE_PUNCT[ch] or ch == " " or ch == "\t" then
            end_idx = end_idx - 1
        else
            break
        end
    end
    local start_idx = end_idx
    while start_idx > 0 and is_chinese_cp(cps[start_idx]) do
        start_idx = start_idx - 1
    end
    if start_idx == end_idx then return nil end
    local chars = {}
    local first = math.max(start_idx + 1, end_idx - 31)
    for i = first, end_idx do
        chars[#chars + 1] = utf8.char(cps[i])
    end
    return table.concat(chars)
end

local function extract_confirmed_prefix(ctx)
    if not ctx or not ctx.get_preedit then return nil end
    local ok, preedit = pcall(ctx.get_preedit, ctx)
    if not ok or not preedit then return nil end
    local sel_start, text = preedit.sel_start, preedit.text
    if type(sel_start) ~= "number" or sel_start <= 0 or type(text) ~= "string" then
        return nil
    end
    local prefix = string.sub(text, 1, sel_start)
    return trailing_chinese_from_prefix(prefix)
end

function M.init(env)
    local config = env.engine.schema.config
    env.enabled = config:get_bool("contextual_pair/enabled") == true
    env.timeout = config:get_int("contextual_pair/timeout_seconds") or 60
    env.limit = clamp(config:get_int("contextual_pair/candidate_limit"), 24, 1, 64)
    env.max_entries = clamp(config:get_int("contextual_pair/max_entries"), 20000, 100, 200000)
    env.compact_interval = clamp(config:get_int("contextual_pair/compact_interval"), 64, 1, 10000)
    env.counts = {}
    env.entry_count = 0
    env.pending_writes = 0
    env.previous = ""
    env.last_commit = 0
    env.last_p2c_seq = ""
    env.last_input = ""
    env.last_top = ""
    env.recent_corrections = {}
    if not env.enabled then return end
    env.path = rime_api.get_user_data_dir() .. "/contextual_pair.tsv"
    local need_compact = false
    local file = io.open(env.path, "r")
    if file then
        for raw_line in file:lines() do
            local line = raw_line:gsub("\r$", "")
            if line ~= "" then
                local before, text, raw_count = line:match("^([^\t]+)\t([^\t]+)\t(%d+)$")
                local is_legacy = false
                if not before then
                    before, text = line:match("^([^\t]+)\t([^\t]+)$")
                    is_legacy = before ~= nil
                end
                local n = raw_count and tonumber(raw_count) or 1
                if before and chinese(before) and chinese(text) and n and n > 0 then
                    local k = key(before, text)
                    if env.counts[k] then
                        need_compact = true
                    else
                        env.entry_count = env.entry_count + 1
                    end
                    if is_legacy then
                        need_compact = true
                    end
                    env.counts[k] = math.min(1000000, (env.counts[k] or 0) + n)
                else
                    need_compact = true
                end
            end
        end
        file:close()
    end
    if not enforce_max_entries(env) and need_compact then
        compact(env)
    end
    env.connection = env.engine.context.commit_notifier:connect(function(ctx)
        ctx:set_property("contextual_pair_preferred", "")
        sync_p2c_commit(ctx, env)
        local text, now = ctx:get_commit_text(), os.time()
        if chinese(text) then
            if env.previous ~= "" and now - env.last_commit <= env.timeout then
                record_pair(env, env.previous, text)
            end
            if env.last_input ~= "" and env.last_top ~= "" and text ~= env.last_top and
                    (utf8.len(text) or 99) <= 4 then
                local buf = env.recent_corrections[env.last_input]
                if not buf then
                    buf = {}
                    env.recent_corrections[env.last_input] = buf
                end
                buf[#buf + 1] = text
                if #buf > 6 then
                    table.remove(buf, 1)
                end
            end
            env.previous = text
            env.last_commit = now
        elseif CLAUSE_PUNCT[text] then
            -- Keep env.previous and env.last_commit intact across clause punctuation.
        else
            env.previous = ""
            env.last_commit = now
        end
        env.last_input = ""
        env.last_top = ""
    end)
end

function M.func(input, env)
    local ctx = env.engine.context
    ctx:set_property("contextual_pair_preferred", "")
    local iter, state = input:iter()
    if not env.enabled or ctx:get_option("ascii_mode") then
        env.last_input = ""
        env.last_top = ""
        for cand in iter, state do yield(cand) end
        return
    end
    sync_p2c_commit(ctx, env)
    local prev = ""
    if env.previous ~= "" and os.time() - env.last_commit <= env.timeout then
        prev = env.previous
    end
    local confirmed_prev = extract_confirmed_prefix(ctx)
    if confirmed_prev and confirmed_prev ~= "" then
        prev = confirmed_prev
    end
    local input_code = type(ctx.input) == "string" and ctx.input or ""
    local corr_counts
    if input_code ~= "" and env.recent_corrections[input_code] then
        corr_counts = {}
        for _, word in ipairs(env.recent_corrections[input_code]) do
            corr_counts[word] = (corr_counts[word] or 0) + 1
        end
    end
    if prev == "" and not corr_counts then
        -- Rime may stop pulling candidates as soon as a page is full.
        env.last_input = input_code
        env.last_top = ""
        local first = true
        for cand in iter, state do
            if first then
                env.last_top = cand.text
                first = false
            end
            yield(cand)
        end
        return
    end
    local candidates = {}
    for cand in iter, state do
        candidates[#candidates + 1] = cand
        if #candidates >= env.limit then break end
    end
    if #candidates == 0 then
        env.last_input = ""
        env.last_top = ""
        return
    end
    local suffixes = {}
    local prev_len = prev ~= "" and utf8.len(prev) or 0
    if prev_len and prev_len > 2 then
        for _, spec in ipairs(SUFFIX_WEIGHTS) do
            local n, w = spec[1], spec[2]
            if n < prev_len then
                local tail = utf8_tail(prev, n)
                if tail and chinese(tail) then
                    suffixes[#suffixes + 1] = { text = tail, weight = w }
                end
            end
        end
    end
    local first, slots, ranked = candidates[1], {}, {}
    for i, cand in ipairs(candidates) do
        -- 不让短片段抢整句，也不改变日期、符号等特殊候选的位置。
        if cand.start == first.start and cand._end == first._end and chinese(cand.text) and
                (cand.type == "phrase" or cand.type == "user_phrase" or cand.type == "sentence") then
            local score = 0
            if prev ~= "" then
                score = (env.counts[key(prev, cand.text)] or 0) * 4
                for _, s in ipairs(suffixes) do
                    local sc = env.counts[key(s.text, cand.text)] or 0
                    if sc > 0 then
                        score = score + sc * s.weight
                        break
                    end
                end
            end
            local r = corr_counts and corr_counts[cand.text] or 0
            if r >= 2 then
                score = score + r * 2.5
            end
            slots[#slots + 1] = i
            ranked[#ranked + 1] = { cand = cand, rank = i, score = score }
        end
    end
    table.sort(ranked, function(a, b)
        if a.score == b.score then return a.rank < b.rank end
        return a.score > b.score
    end)
    for i, slot in ipairs(slots) do candidates[slot] = ranked[i].cand end
    if slots[1] == 1 and ranked[1].score > 0 then
        ctx:set_property("contextual_pair_preferred", candidates[1].text)
    end
    env.last_input = input_code
    env.last_top = candidates[1].text
    for _, cand in ipairs(candidates) do yield(cand) end
    for cand in iter, state do yield(cand) end
end

function M.fini(env)
    if env.pending_writes and env.pending_writes > 0 then
        compact(env)
    end
    if env.connection then
        env.connection:disconnect()
        env.connection = nil
    end
end

return M
