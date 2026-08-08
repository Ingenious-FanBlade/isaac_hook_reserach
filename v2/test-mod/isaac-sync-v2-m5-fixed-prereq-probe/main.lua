local mod = RegisterMod("Isaac Sync V2 M5-fixed Prerequisite Probe", 1)

local function marker()
    local value = rawget(_G, "IsaacSyncProbeMark")
    return type(value) == "function" and value or nil
end

local function quantize(value)
    local scaled = value * 1000.0
    if scaled >= 0 then
        return math.floor(scaled + 0.5)
    end
    return math.ceil(scaled - 0.5)
end

local function publishPlayers()
    local mark = marker()
    if mark == nil then return end

    local game = Game()
    local count = game:GetNumPlayers()
    for playerIndex = 0, count - 1 do
        local player = Isaac.GetPlayer(playerIndex)
        mark(1, playerIndex, player.ControllerIndex, player.InitSeed)

        local movement = player:GetMovementInput()
        mark(2, playerIndex, quantize(movement.X), quantize(movement.Y))
    end
end

local function onGameStarted(_, continued)
    local mark = marker()
    if mark ~= nil then
        mark(3, 1, continued and 1 or 0, Game():GetFrameCount())
    end
end

local function onGameExit(_, shouldSave)
    local mark = marker()
    if mark ~= nil then
        mark(3, 2, shouldSave and 1 or 0, Game():GetFrameCount())
    end
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, publishPlayers)
mod:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, onGameStarted)
mod:AddCallback(ModCallbacks.MC_PRE_GAME_EXIT, onGameExit)
