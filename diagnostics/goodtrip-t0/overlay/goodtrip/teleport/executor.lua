local Executor = {}

function Executor.new(deps)
    local instance = {}

    function instance:execute(command)
        if type(command) ~= "table" or type(command.gid) ~= "number" or
            math.type(command.gid) ~= "integer" or command.gid < 0 or command.gid > 168 then
            local result = { ok = false, reason = "INVALID_COMMAND" }
            if deps.trace then deps.trace:validationResult(command, result) end
            return result
        end
        local validation = deps.validate(command)
        if deps.trace then deps.trace:validationResult(command, validation or { ok = true }) end
        if validation and validation.ok == false then
            return validation
        end

        if deps.prepare == nil then
            local ok, reason = deps.perform(command)
            if ok then return { ok = true } end
            return { ok = false, reason = reason or "EXECUTION_REJECTED" }
        end

        local plan = deps.prepare(command)
        if deps.trace then deps.trace:planReady(command, plan) end
        if plan == nil or plan.ok == false then
            return { ok = false, reason = plan and plan.reason or "EXECUTION_REJECTED" }
        end

        -- Side effects stay in one deterministic order on every peer.
        for _ = 1, plan.curseDamageCount or 0 do
            deps.effects:damage(plan.player)
        end
        deps.effects:resetDoors()
        if plan.removeMaze then deps.effects:removeMaze() end
        for _, gridIndex in ipairs(plan.route or {}) do
            deps.effects:changeRoom(gridIndex)
        end
        if plan.addTime and plan.addTime > 0 then
            deps.effects:addTime(plan.addTime)
        end
        if deps.trace then deps.trace:beforeTransition(command) end
        deps.effects:startTransition(plan.gid, plan.animationId)
        if deps.trace then deps.trace:transitionCalled(command) end
        if plan.playMusic then deps.effects:playMusic() end
        deps.effects:setCooldown(plan.cooldown)
        return { ok = true }
    end

    function instance:onNewRoom()
        if deps.effects and deps.effects.onNewRoom then deps.effects:onNewRoom() end
        if deps.onNewRoom then deps.onNewRoom() end
    end

    return instance
end

return Executor

