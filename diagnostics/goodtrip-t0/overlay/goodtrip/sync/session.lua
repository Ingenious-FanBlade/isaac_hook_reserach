local SyncSession = {}

SyncSession.State = {
    API_ABSENT = "API_ABSENT",
    READY_NO_ROSTER = "READY_NO_ROSTER",
    ROSTER_WAITING = "ROSTER_WAITING",
    ACTIVE = "ACTIVE",
    SESSION_REJECTED = "SESSION_REJECTED",
    FAILED_CLOSED = "FAILED_CLOSED",
}

local SEND_RETRY_LIMIT = 12

local function isInteger(value)
    return type(value) == "number" and math.type(value) == "integer"
end

function SyncSession.new(deps)
    local state = SyncSession.State.API_ABSENT
    local registered = false
    local started = false
    local port = nil
    local frozenMapping = nil
    local frozenPeerCount = nil
    local frozenLocalSlot = nil
    local localPlayerIndex = nil
    local pending = nil
    local lastTeleportFrame = nil
    local rosterRecognized = false
    local desiredMapHeld = false
    local scheduledMapHeld = false
    local instance = {}

    local function notify(message)
        if deps.notice then deps.notice(message) end
    end

    local function dropActive(reason, forceReset)
        local hadActiveSession = frozenMapping ~= nil
        frozenMapping = nil
        frozenPeerCount = nil
        frozenLocalSlot = nil
        localPlayerIndex = nil
        lastTeleportFrame = nil
        scheduledMapHeld = false
        if pending ~= nil then
            pending = nil
            if reason then notify(reason) end
        end
        if (hadActiveSession or forceReset) and deps.onSessionReset then
            deps.onSessionReset()
        end
    end

    local function failClosed(message)
        dropActive()
        state = SyncSession.State.FAILED_CLOSED
        notify(message)
    end

    local function rejectSession(message)
        dropActive()
        state = SyncSession.State.SESSION_REJECTED
        notify(message)
    end

    local function validateRoster(peerCount, localSlot)
        return isInteger(peerCount) and peerCount >= 2 and peerCount <= 4 and
            isInteger(localSlot) and localSlot >= 0 and localSlot < peerCount
    end

    local function buildMapping(peerCount)
        local mapping = {}
        local seen = {}
        for slot = 0, peerCount - 1 do
            local playerIndex = deps.adapter:getPlayerIndexForSlot(slot)
            if not isInteger(playerIndex) or playerIndex < 0 or playerIndex >= peerCount or
                seen[playerIndex] then
                return nil
            end
            mapping[slot] = playerIndex
            seen[playerIndex] = true
        end
        return mapping
    end

    local function sameMapping(left, right, peerCount)
        if left == nil or right == nil then return false end
        for slot = 0, peerCount - 1 do
            if left[slot] ~= right[slot] then return false end
        end
        return true
    end

    local function flushMapHeld()
        if desiredMapHeld == scheduledMapHeld then return { ok = true, unchanged = true } end
        if state ~= SyncSession.State.ACTIVE or not deps.adapter:isActive() then
            return { ok = false, reason = "SYNC_NOT_ACTIVE" }
        end
        local payload, encodeError = deps.protocol.encodeMapHeld(desiredMapHeld)
        if payload == nil then return { ok = false, reason = encodeError } end
        local targetFrame, err = deps.adapter:send(
            port, deps.protocol.OPCODE_MAP_HELD, payload)
        if targetFrame == nil then
            return { ok = true, pending = true, error = err }
        end
        scheduledMapHeld = desiredMapHeld
        return { ok = true, targetFrame = targetFrame }
    end

    local function flushPending(initialAttempt)
        if pending == nil then return nil end
        if state ~= SyncSession.State.ACTIVE or not deps.adapter:isActive() then
            pending = nil
            notify("Online teleport request expired because Isaac.Sync left ACTIVE.")
            return { ok = false, reason = "SYNC_LEFT_ACTIVE" }
        end
        if deps.canSendIntent and not deps.canSendIntent(pending.intent) then
            pending = nil
            notify("Online teleport request expired before it could be queued.")
            return { ok = false, reason = "STALE_INTENT" }
        end
        -- A map-key edge must be scheduled before a teleport produced by the
        -- same input frame. Failed Sends have no native queue side effects.
        if desiredMapHeld ~= scheduledMapHeld then
            return { ok = true, pending = true }
        end
        local targetFrame, err = deps.adapter:send(
            port, deps.protocol.OPCODE_TELEPORT, pending.payload)
        if targetFrame ~= nil then
            pending = nil
            return { ok = true, targetFrame = targetFrame }
        end
        pending.lastError = err
        if not initialAttempt then
            pending.retriesRemaining = pending.retriesRemaining - 1
        end
        if pending.retriesRemaining <= 0 then
            pending = nil
            notify("Online teleport could not be queued: " .. tostring(err))
            if deps.onSendFailure then deps.onSendFailure() end
            return { ok = false, reason = "SEND_RETRY_EXHAUSTED" }
        end
        return { ok = true, pending = true }
    end

    function instance:handleOperation(senderSlot, opcode, payload, frame)
        if state ~= SyncSession.State.ACTIVE then
            error("GoodTrip Sync operation received outside ACTIVE")
        end
        local peerCount = deps.adapter:getPeerCount()
        if not isInteger(peerCount) or peerCount ~= frozenPeerCount or
            not isInteger(senderSlot) or senderSlot < 0 or senderSlot >= peerCount then
            error("GoodTrip Sync sender slot is outside the frozen roster")
        end
        if not isInteger(frame) then
            error("GoodTrip Sync operation frame is invalid")
        end
        local command, decodeError = deps.protocol.decode(opcode, payload)
        if command == nil then
            error("GoodTrip Sync payload is invalid: " .. tostring(decodeError))
        end
        local playerIndex = deps.adapter:getPlayerIndexForSlot(senderSlot)
        if not isInteger(playerIndex) or playerIndex ~= frozenMapping[senderSlot] then
            error("GoodTrip Sync player mapping changed")
        end
        -- M6 dispatches senders in slot order. Control state belongs to each
        -- mapped player, while only the first teleport per frame wins.
        if command.kind == "teleport" then
            if lastTeleportFrame == frame then
                return { ignored = true }
            end
            lastTeleportFrame = frame
        end
        command.playerIndex = playerIndex
        command.senderSlot = senderSlot
        command.localSlot = frozenLocalSlot
        command.frame = frame
        command.fromSync = true
        if command.kind == "teleport" and deps.trace then
            deps.trace:dispatchBegin(command, frozenLocalSlot)
        end
        local outcome = deps.onOperation(command)
        return { handled = true, outcome = outcome }
    end

    local function registerAndStart()
        if not registered then
            local registerError
            port, registerError = deps.adapter:register(
                deps.protocol.SYNC_ID,
                deps.protocol.SYNC_VERSION,
                function(senderSlot, opcode, payload, frame)
                    return instance:handleOperation(senderSlot, opcode, payload, frame)
                end)
            if not isInteger(port) or port < 1 or port > 65535 then
                failClosed("Isaac.Sync.Register failed: " .. tostring(registerError))
                return false
            end
            registered = true
        end
        if not started then
            local ok, startError = deps.adapter:start()
            if ok ~= true then
                failClosed("Isaac.Sync.Start failed: " .. tostring(startError))
                return false
            end
            started = true
        end
        return true
    end

    function instance:update()
        if state == SyncSession.State.FAILED_CLOSED then
            return state
        end
        local probe = deps.adapter:probe()
        if probe == "ABSENT" then
            dropActive()
            if rosterRecognized then
                state = SyncSession.State.FAILED_CLOSED
                notify("Isaac.Sync disappeared after an online roster was identified.")
            else
                state = SyncSession.State.API_ABSENT
            end
            return state
        end
        if probe ~= "AVAILABLE" then
            failClosed("Isaac.Sync API is incompatible; GoodTrip teleport is disabled.")
            return state
        end
        if not registerAndStart() then
            return state
        end

        local peerCount = deps.adapter:getPeerCount()
        if peerCount == nil then
            dropActive()
            state = rosterRecognized and SyncSession.State.ROSTER_WAITING or
                SyncSession.State.READY_NO_ROSTER
            return state
        end
        local localSlot = deps.adapter:getLocalSlot()
        rosterRecognized = true
        if not validateRoster(peerCount, localSlot) then
            rejectSession("Isaac.Sync exposed an invalid frozen roster.")
            return state
        end
        if state == SyncSession.State.SESSION_REJECTED then
            return state
        end
        if not deps.adapter:isActive() then
            dropActive()
            state = SyncSession.State.ROSTER_WAITING
            return state
        end

        local mapping = buildMapping(peerCount)
        if mapping == nil then
            rejectSession("Isaac.Sync player mapping is unavailable.")
            return state
        end
        if frozenMapping ~= nil and not sameMapping(frozenMapping, mapping, peerCount) then
            rejectSession("Isaac.Sync player mapping changed; waiting for a new session.")
            return state
        end
        if frozenLocalSlot ~= nil and localSlot ~= frozenLocalSlot then
            rejectSession("Isaac.Sync local slot changed; waiting for a new session.")
            return state
        end
        if frozenMapping == nil then
            frozenMapping = mapping
            frozenPeerCount = peerCount
            frozenLocalSlot = localSlot
            localPlayerIndex = mapping[localSlot]
            lastTeleportFrame = nil
        end
        state = SyncSession.State.ACTIVE
        flushMapHeld()
        flushPending(false)
        return state
    end

    function instance:setLocalMapHeld(held)
        if type(held) ~= "boolean" then
            error("GoodTrip Sync map-held state must be boolean")
        end
        local changed = desiredMapHeld ~= held
        desiredMapHeld = held
        return changed
    end

    function instance:submit(intent)
        if state ~= SyncSession.State.ACTIVE then
            return { ok = false, reason = "SYNC_NOT_ACTIVE" }
        end
        if pending ~= nil then
            return { ok = false, reason = "SYNC_REQUEST_PENDING" }
        end
        local payload, encodeError = deps.protocol.encode(intent)
        if payload == nil then
            return { ok = false, reason = encodeError }
        end
        pending = {
            intent = intent,
            payload = payload,
            retriesRemaining = SEND_RETRY_LIMIT,
            lastError = nil,
        }
        return flushPending(true)
    end

    function instance:status()
        return state
    end

    function instance:allowsLocalTeleport()
        return not rosterRecognized and (state == SyncSession.State.API_ABSENT or
            state == SyncSession.State.READY_NO_ROSTER)
    end

    function instance:hasOnlineRoster()
        return rosterRecognized
    end

    function instance:resetSession()
        desiredMapHeld = false
        dropActive(nil, true)
        rosterRecognized = false
        state = SyncSession.State.API_ABSENT
    end

    function instance:getLocalPlayerIndex()
        return localPlayerIndex
    end

    function instance:getPort()
        return port
    end

    return instance
end

return SyncSession

