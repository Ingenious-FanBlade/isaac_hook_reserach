local Coordinator = {}

local function copyIntent(intent)
    local travel = intent.travel or {}
    return {
        gid = intent.gid,
        targetPlayer = intent.targetPlayer,
        fromSync = intent.fromSync == true,
        -- Preserve diagnostic identity across the immutable coordinator copy.
        -- These fields are read-only metadata and do not affect teleport policy
        -- or execution side effects.
        frame = intent.frame,
        senderSlot = intent.senderSlot,
        localSlot = intent.localSlot,
        playerIndex = intent.playerIndex,
        travel = {
            fastTransition = travel.fastTransition == true,
            teleportAnimation = travel.teleportAnimation == true,
            fairTripTime = travel.fairTripTime == true,
        },
    }
end

function Coordinator.new(deps)
    local pending = nil
    local instance = {}

    function instance:request(intent)
        if pending ~= nil then
            return { accepted = false, reason = "REQUEST_PENDING" }
        end
        local immutableIntent = copyIntent(intent)
        local decision = deps.evaluate(immutableIntent)
        if not decision.allowed then
            if deps.onRejected then deps.onRejected(decision.reason) end
            return { accepted = false, reason = decision.reason }
        end
        pending = immutableIntent
        return { accepted = true }
    end

    function instance:update()
        if pending == nil then
            return nil
        end
        local intent = pending
        pending = nil
        local decision = deps.evaluate(intent)
        if not decision.allowed then
            if deps.onRejected then deps.onRejected(decision.reason) end
            return { ok = false, reason = decision.reason }
        end
        return deps.dispatch(intent)
    end

    function instance:executeSynced(command)
        local copy = copyIntent(command)
        copy.fromSync = true
        return deps.executor:execute(copy)
    end

    function instance:hasPending()
        return pending ~= nil
    end

    return instance
end

return Coordinator
