local mod = RegisterMod("Isaac Sync V2 M5-fixed Map Button Probe", 1)

local PREFIX = "[IsaacSyncV2/M5-fixed-map-button] "
local mappingSignature = nil
local unavailableLogged = false

local function log(message)
    Isaac.DebugString(PREFIX .. message)
end

local function readMapping(sync)
    local peerCount = sync.GetPeerCount()
    if type(peerCount) ~= "number" or math.type(peerCount) ~= "integer" or
       peerCount < 2 or peerCount > 4 then
        return nil, "frozen peer roster is unavailable"
    end

    local mapping = { peerCount = peerCount }
    local seenPlayers = {}
    local parts = {}
    for slot = 0, peerCount - 1 do
        local playerIndex, err = sync.GetPlayerIndexForSlot(slot)
        if type(playerIndex) ~= "number" or math.type(playerIndex) ~= "integer" or
           playerIndex < 0 or playerIndex >= peerCount then
            return nil, "slot " .. slot .. " mapping failed: " .. tostring(err)
        end
        if seenPlayers[playerIndex] then
            return nil, "mapping is not a bijection at player " .. playerIndex
        end
        local player = Isaac.GetPlayer(playerIndex)
        if player == nil then
            return nil, "Isaac.GetPlayer(" .. playerIndex .. ") returned nil"
        end
        seenPlayers[playerIndex] = true
        mapping[slot] = {
            playerIndex = playerIndex,
            player = player,
            controllerIndex = player.ControllerIndex,
        }
        parts[#parts + 1] = "slot" .. slot .. "->player" .. playerIndex
    end
    return mapping, table.concat(parts, ", ")
end

function mod:PostRender()
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.GetPeerCount) ~= "function" or
       type(sync.GetPlayerIndexForSlot) ~= "function" then
        if not unavailableLogged then
            log("waiting for the M5-fixed player mapping API")
            unavailableLogged = true
        end
        mappingSignature = nil
        return
    end

    local mapping, signatureOrError = readMapping(sync)
    if mapping == nil then
        if not unavailableLogged then
            log("waiting: " .. signatureOrError)
            unavailableLogged = true
        end
        mappingSignature = nil
        return
    end

    unavailableLogged = false
    if mappingSignature ~= signatureOrError then
        mappingSignature = signatureOrError
        log("mapping ready: " .. mappingSignature)
    end

    for slot = 0, mapping.peerCount - 1 do
        local entry = mapping[slot]
        if Input.IsActionTriggered(ButtonAction.ACTION_MAP, 0) then
            log("ACTION_MAP triggered slot=" .. slot ..
                " player=" .. entry.playerIndex ..
                " canFly=" .. tostring(entry.player.CanFly) .. 
                "controllerIndex=" .. tostring(entry.controllerIndex))
        end
    end
end

mod:AddCallback(ModCallbacks.MC_POST_RENDER, mod.PostRender)
