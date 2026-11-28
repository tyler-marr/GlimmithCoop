-- GlimmithCoop: probe stage.
-- Hooks the puzzle change events and logs what state we can read, so we can
-- work out how to capture a move on one PC and replay it on the other.
-- Output goes to the UE4SS console and ue4ss/UE4SS.log, prefixed [GCoop].

local TAG = "[GCoop] "
local function log(fmt, ...)
    print(TAG .. string.format(fmt, ...) .. "\n")
end

local CUBE = "/Game/AGeri/Puzzles/PuzzleCube.PuzzleCube_C:"
local EVENTS = {
    "BPI_OnEnter", "BPI_OnExit",
    "BPI_OnBorderPlaced", "BPI_OnBorderUnplaced",
    "BPI_OnBorderErased", "BPI_OnBorderUnerased",
    "BPI_OnCellColorChanged", "BPI_OnUndo", "BPI_OnRestart",
    "BPI_OnPuzzleSolved",
}

local function valid(o)
    return o ~= nil and o.IsValid ~= nil and o:IsValid()
end

-- Unwrap a UE4SS value (RemoteUnrealParam / FString / number) to a plain string.
local function plain(v)
    if type(v) == "userdata" and v.get then
        local ok, inner = pcall(function() return v:get() end)
        if ok then v = inner end
    end
    if type(v) == "userdata" and v.ToString then
        local ok, s = pcall(function() return v:ToString() end)
        if ok then return s end
    end
    return tostring(v)
end

-- Turn a UE4SS TArray (of FString / numbers / enums) into a Lua table of strings.
local function arrayToList(arr)
    local out = {}
    if arr == nil then return out end
    if type(arr) == "table" then
        for _, v in ipairs(arr) do out[#out + 1] = plain(v) end
        return out
    end
    local ok = pcall(function()
        arr:ForEach(function(_, elem)
            local v = elem:get()
            if type(v) == "userdata" and v.ToString then v = v:ToString() end
            out[#out + 1] = tostring(v)
        end)
    end)
    if not ok then out[#out + 1] = "<unreadable " .. tostring(arr) .. ">" end
    return out
end

local function cubeId(cube)
    local ok, id = pcall(function()
        return cube.PuzzleDirectory:ToString() .. "/" .. cube.PuzzleFile:ToString()
    end)
    return ok and id or "?"
end

-- 1) What does PuzzleGrid:SaveToString() give us? (definition only, or live state too?)
-- Prints everything the first time per puzzle, then only lines that changed.
local lastGridString = {}
local function dumpGridString(cube)
    local grid = cube.PuzzleGrid
    if not valid(grid) then log("  PuzzleGrid not valid"); return end
    local ok, res = pcall(function() return grid:SaveToString() end)
    if not ok then log("  SaveToString failed: %s", tostring(res)); return end
    local lines = arrayToList(res)
    local id = cubeId(cube)
    local prev = lastGridString[id]
    if prev == nil then
        log("  SaveToString -> %d lines (full)", #lines)
        for i, l in ipairs(lines) do log("    %02d| %s", i, l) end
    else
        local changed = 0
        for i = 1, math.max(#lines, #prev) do
            if lines[i] ~= prev[i] then
                changed = changed + 1
                log("    %02d- %s", i, tostring(prev[i]))
                log("    %02d+ %s", i, tostring(lines[i]))
            end
        end
        log("  SaveToString -> %d lines, %d changed", #lines, changed)
    end
    lastGridString[id] = lines
end

-- 2) What does the save data hold for this puzzle right now?
local function dumpSaveData(cube)
    local pm = FindFirstOf("PuzzleManager")
    if not valid(pm) then log("  PuzzleManager not found"); return end
    local save = pm.ActiveSaveData
    if not valid(save) then log("  ActiveSaveData not valid"); return end
    local found = false
    local ok, err = pcall(function()
        save.PuzzleData:ForEach(function(k, v)
            local key = k:get():ToString()
            local id = cubeId(cube)
            if id:find(key, 1, true) or key:find(cube.PuzzleFile:ToString(), 1, true) then
                found = true
                local d = v:get()
                log("  save[%s] solved=%s opened=%s", key, tostring(d.HasBeenSolved), tostring(d.HasBeenOpened))
                log("    EdgeStates : %s", table.concat(arrayToList(d.EdgeStates), ","))
                log("    CellColors : %s", table.concat(arrayToList(d.CellColors), ","))
                log("    ComponentIDs: %s", table.concat(arrayToList(d.StableComponentIDs), ","))
            end
        end)
    end)
    if not ok then log("  PuzzleData read failed: %s", tostring(err)) end
    if ok and not found then log("  no save entry matched %s", cubeId(cube)) end
end

-- Save data only changes on exit (probe run 1), so only dump it at these points.
local SAVE_DUMP_EVENTS = { BPI_OnEnter = true, BPI_OnExit = true, F7 = true }

local lastPuzzleFile = nil

local function report(eventName, cube)
    log("== %s on %s", eventName, cubeId(cube))
    dumpGridString(cube)
    if SAVE_DUMP_EVENTS[eventName] then dumpSaveData(cube) end
    if eventName == "BPI_OnExit" then
        local ok, f = pcall(function() return cube.PuzzleFile:ToString() end)
        if ok then lastPuzzleFile = f end
    end
end

-- F8 (outside a puzzle): write one Border into the save data of the puzzle you
-- just left, to test whether re-entering the puzzle loads state from save data.
local function writeTest()
    if lastPuzzleFile == nil then log("F8: leave a puzzle first"); return end
    local pm = FindFirstOf("PuzzleManager")
    if not valid(pm) or not valid(pm.ActiveSaveData) then log("F8: no save data"); return end
    local done = false
    local ok, err = pcall(function()
        pm.ActiveSaveData.PuzzleData:ForEach(function(k, v)
            if done then return end
            local key = k:get():ToString()
            if key:find(lastPuzzleFile, 1, true) then
                local edges = v:get().EdgeStates
                local n = edges:GetArrayNum()
                -- pick an Unknown edge near the middle of the list so it's an interior edge
                for step = 0, n - 1 do
                    local i = ((n // 2 + step) % n) + 1 -- TArray is 1-based in UE4SS Lua
                    if tonumber(plain(edges[i])) == 0 then
                        edges[i] = 2
                        log("F8: %s edge #%d (0-based %d): Unknown -> Border, read back = %s",
                            key, i, i - 1, plain(edges[i]))
                        done = true
                        return
                    end
                end
                log("F8: no Unknown edge found in %s", key)
                done = true
            end
        end)
    end)
    if not ok then log("F8 failed: %s", tostring(err)) end
    if ok and not done then log("F8: no save entry for %s", lastPuzzleFile) end
end

RegisterKeyBind(Key.F8, function()
    ExecuteInGameThread(function()
        local ok, err = pcall(writeTest)
        if not ok then log("F8 error: %s", tostring(err)) end
    end)
end)

local function currentCube()
    local ui = FindFirstOf("PuzzleUIWidget")
    if valid(ui) and valid(ui.CurrentPuzzleCube) then return ui.CurrentPuzzleCube end
    local cam = FindFirstOf("GeriMapCamera")
    if valid(cam) and valid(cam.PuzzleActor) then return cam.PuzzleActor end
    return nil
end

-- The PuzzleCube Blueprint class only exists once the map has loaded,
-- so keep trying to register until it works.
local hooked = false
local function tryHook()
    if hooked then return true end
    local ok = pcall(function()
        for _, ev in ipairs(EVENTS) do
            RegisterHook(CUBE .. ev, function(self)
                local cube = self:get()
                local ok2, err = pcall(report, ev, cube)
                if not ok2 then log("report error: %s", tostring(err)) end
            end)
        end
    end)
    if ok then
        hooked = true
        log("hooked %d puzzle events", #EVENTS)
    end
    return hooked
end

LoopAsync(2000, function()
    return tryHook() -- returning true stops the loop
end)

-- F7: dump the current puzzle on demand.
RegisterKeyBind(Key.F7, function()
    ExecuteInGameThread(function()
        local cube = currentCube()
        if cube then report("F7", cube) else log("F7: not in a puzzle") end
    end)
end)

log("probe loaded")
