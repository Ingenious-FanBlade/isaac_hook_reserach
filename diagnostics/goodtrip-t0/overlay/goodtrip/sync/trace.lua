local Trace = {}

local UINT32_MASK = 0xFFFFFFFF
local FNV_PRIME_LOW = 0x1B3
local FNV_PRIME_HIGH = 0x100
local ZERO_HASH = "0000000000000000"

local function isInteger(value)
    return type(value) == "number" and math.type(value) == "integer"
end

local function boolToken(value)
    if value == true then return "1" end
    if value == false then return "0" end
    return "na"
end

local function reasonToken(value)
    if type(value) ~= "string" or value == "" then return "UNKNOWN" end
    local token = string.upper(value):gsub("[^A-Z0-9_]", "_")
    token = token:gsub("_+", "_"):gsub("^_", ""):gsub("_$", "")
    return token ~= "" and token or "UNKNOWN"
end

local function gameFrame()
    local ok, value = pcall(function() return Game():GetFrameCount() end)
    return ok and isInteger(value) and value or -1
end

local function flagsFor(command)
    local travel = command and command.travel or {}
    local flags = 0
    if travel.fastTransition == true then flags = flags | 1 end
    if travel.teleportAnimation == true then flags = flags | 2 end
    if travel.fairTripTime == true then flags = flags | 4 end
    return flags
end

local function fnv1a64(text)
    local high = 0xCBF29CE4
    local low = 0x84222325
    for index = 1, #text do
        low = (low ~ string.byte(text, index)) & UINT32_MASK
        local product = low * FNV_PRIME_LOW
        local nextLow = product & UINT32_MASK
        local carry = product >> 32
        high = (high * FNV_PRIME_LOW + low * FNV_PRIME_HIGH + carry) & UINT32_MASK
        low = nextLow
    end
    return string.format("%08X%08X", high, low)
end

local function routeCsv(route)
    local values = {}
    for _, gridIndex in ipairs(route or {}) do
        values[#values + 1] = tostring(isInteger(gridIndex) and gridIndex or -1)
    end
    return table.concat(values, ",")
end

local function normalizePlan(command, plan)
    local route = routeCsv(plan.route)
    local normalized = {
        transitionGid = isInteger(plan.gid) and plan.gid or -1,
        route = route,
        curseDamageCount = isInteger(plan.curseDamageCount) and plan.curseDamageCount or -1,
        removeMaze = plan.removeMaze == true,
        addTime = isInteger(plan.addTime) and plan.addTime or -1,
        animationId = isInteger(plan.animationId) and plan.animationId or -1,
        cooldown = isInteger(plan.cooldown) and plan.cooldown or -1,
        playMusic = plan.playMusic == true,
    }
    local canonical = table.concat({
        tostring(command.gid),
        tostring(command.playerIndex),
        tostring(normalized.transitionGid),
        normalized.route,
        tostring(normalized.curseDamageCount),
        normalized.removeMaze and "1" or "0",
        tostring(normalized.addTime),
        tostring(normalized.animationId),
        tostring(normalized.cooldown),
        normalized.playMusic and "1" or "0",
    }, "|")
    normalized.hash = fnv1a64(canonical)
    return normalized
end

local function emptyPlan()
    return {
        hash = ZERO_HASH,
        transitionGid = -1,
        route = "",
        curseDamageCount = -1,
        removeMaze = nil,
        addTime = -1,
        animationId = -1,
        cooldown = -1,
        playMusic = nil,
    }
end

function Trace.new(deps)
    local active = nil
    local instance = {}

    local function captureRooms(command)
        local current = deps.floor:currentRoom()
        local target = deps.floor:roomByGrid(command.gid) or deps.floor:roomBySafe(command.gid)
        return current and current.gridIndex or -99, target and target.gridIndex or -99
    end

    local function observed(command)
        local currentRoom, targetRoom = captureRooms(command)
        return {
            gameFrame = gameFrame(),
            currentRoom = currentRoom,
            targetRoom = targetRoom,
        }
    end

    local function emit(phase, state, outcome, plan, snapshot)
        if state == nil then return end
        snapshot = snapshot or observed(state.command)
        plan = plan or emptyPlan()
        outcome = outcome or { ok = nil, reason = "NA" }
        local route = plan.route ~= "" and plan.route or "-"
        local line = string.format(
            "GT_SYNC_TRACE_V2 phase=%s operationFrame=%d gameFrame=%d senderSlot=%d localSlot=%d gid=%d flags=%d playerIndex=%d currentRoom=%d targetRoom=%d ok=%s reason=%s planHash=%s transitionGid=%d route=%s curseDamageCount=%d removeMaze=%s addTime=%d animationId=%d cooldown=%d playMusic=%s",
            phase,
            state.command.frame,
            snapshot.gameFrame,
            state.command.senderSlot,
            state.localSlot,
            state.command.gid,
            flagsFor(state.command),
            state.command.playerIndex,
            snapshot.currentRoom,
            snapshot.targetRoom,
            boolToken(outcome.ok),
            outcome.reason,
            plan.hash,
            plan.transitionGid,
            route,
            plan.curseDamageCount,
            boolToken(plan.removeMaze),
            plan.addTime,
            plan.animationId,
            plan.cooldown,
            boolToken(plan.playMusic))
        if Isaac and type(Isaac.DebugString) == "function" then
            pcall(Isaac.DebugString, line)
        end
    end

    local function matches(command)
        return active ~= nil and command ~= nil and command.fromSync == true and
            active.command.frame == command.frame and
            active.command.senderSlot == command.senderSlot and
            active.command.gid == command.gid
    end

    local function finishIfComplete()
        if active and active.postUpdateEmitted and active.newRoomEmitted then active = nil end
    end

    local function emitObservedPhase(phase, snapshot)
        if active == nil or active.plan == nil then return end
        emit(phase, active, { ok = true, reason = "OK" }, active.plan, snapshot)
        if phase == "post_update" then active.postUpdateEmitted = true end
        if phase == "new_room" then active.newRoomEmitted = true end
        finishIfComplete()
    end

    local function flushDeferred()
        if active == nil then return end
        local postUpdate = active.deferredPostUpdate
        local newRoom = active.deferredNewRoom
        active.deferredPostUpdate = nil
        active.deferredNewRoom = nil
        -- A synchronous room transition may re-enter either callback before
        -- StartRoomTransition returns. Always publish cached observations in
        -- the contract order after transition_called, independent of callback
        -- re-entry order.
        if postUpdate ~= nil then emitObservedPhase("post_update", postUpdate) end
        if active ~= nil and newRoom ~= nil then emitObservedPhase("new_room", newRoom) end
    end

    function instance:dispatchBegin(command, localSlot)
        if command == nil or command.kind ~= "teleport" or command.fromSync ~= true then return end
        active = {
            command = command,
            localSlot = isInteger(localSlot) and localSlot or -1,
            plan = nil,
            transitionPending = false,
            transitionCalled = false,
            postUpdateEmitted = false,
            newRoomEmitted = false,
            deferredPostUpdate = nil,
            deferredNewRoom = nil,
        }
        emit("dispatch_begin", active, { ok = nil, reason = "NA" }, emptyPlan())
    end

    function instance:validationResult(command, result)
        if not matches(command) then return end
        local ok = result == nil or result.ok ~= false
        emit("validate_result", active, {
            ok = ok,
            reason = ok and "OK" or reasonToken(result and result.reason),
        }, emptyPlan())
        if not ok then active = nil end
    end

    function instance:planReady(command, plan)
        if not matches(command) then return end
        local ok = plan ~= nil and plan.ok ~= false
        if not ok then
            emit("plan_ready", active, {
                ok = false,
                reason = reasonToken(plan and plan.reason or "EXECUTION_REJECTED"),
            }, emptyPlan())
            active = nil
            return
        end
        active.plan = normalizePlan(command, plan)
        emit("plan_ready", active, { ok = true, reason = "OK" }, active.plan)
    end

    function instance:beforeTransition(command)
        if not matches(command) or active.plan == nil then return end
        active.transitionPending = true
    end

    function instance:transitionCalled(command)
        if not matches(command) or active.plan == nil then return end
        active.transitionPending = false
        active.transitionCalled = true
        emit("transition_called", active, { ok = true, reason = "OK" }, active.plan)
        flushDeferred()
    end

    local function observePhase(phase)
        if active == nil or active.plan == nil then return end
        local snapshot = observed(active.command)
        if active.transitionCalled then
            emitObservedPhase(phase, snapshot)
        elseif active.transitionPending then
            if phase == "post_update" and active.deferredPostUpdate == nil then
                active.deferredPostUpdate = snapshot
            elseif phase == "new_room" and active.deferredNewRoom == nil then
                active.deferredNewRoom = snapshot
            end
        end
    end

    function instance:onPostUpdate()
        if active and not active.postUpdateEmitted then observePhase("post_update") end
    end

    function instance:onNewRoom()
        if active and not active.newRoomEmitted then observePhase("new_room") end
    end

    function instance:reset()
        active = nil
    end

    local function failOpen(method)
        return function(self, ...)
            -- Trace is diagnostic-only. A bad observation or logging failure
            -- must never change validation, planning, or teleport side effects.
            pcall(method, self, ...)
        end
    end

    for _, name in ipairs({
        "dispatchBegin",
        "validationResult",
        "planReady",
        "beforeTransition",
        "transitionCalled",
        "onPostUpdate",
        "onNewRoom",
        "reset",
    }) do
        instance[name] = failOpen(instance[name])
    end

    return instance
end

return Trace
