local KToggleDebug10 = RegisterMod("K Toggle Debug 10", 1)

-- This manifest must be byte-for-byte identical on every peer.
local SYNC_ID = "dev.isaacsync.k-toggle-debug-10"
local SYNC_VERSION = 1
local OPCODE_SET_DEBUG_10 = 1

local registered = false
local syncPort = nil
local startRequested = false
local initializationFailed = false
local initializationError = nil
local activeSession = false
local debug10Enabled = false

local function log(message)
    Isaac.DebugString("[K Toggle Debug 10] " .. tostring(message))
end

local function setDebug10Enabled(enabled)
    if debug10Enabled ~= enabled then
        -- The base Lua API exposes the toggle command but not the game's debug
        -- flag bitset. The synchronized boolean is therefore the source of
        -- truth, starting from the game's normal DEBUG 10 = OFF state.
        Isaac.ExecuteCommand("debug 10")
        debug10Enabled = enabled
    end
end

local function onSyncOperation(senderSlot, opcode, payload, frame)
    local peerCount = Isaac.Sync.GetPeerCount()
    if type(peerCount) ~= "number" or math.type(peerCount) ~= "integer" or
       type(senderSlot) ~= "number" or math.type(senderSlot) ~= "integer" or
       senderSlot < 0 or senderSlot >= peerCount then
        error("received an invalid sender slot: " .. tostring(senderSlot))
    end
    if opcode ~= OPCODE_SET_DEBUG_10 then
        error("received an unknown opcode: " .. tostring(opcode))
    end
    if type(payload) ~= "number" or math.type(payload) ~= "integer" or
       (payload ~= 0 and payload ~= 1) then
        error("received an invalid debug 10 state: " .. tostring(payload))
    end

    local enabled = payload == 1
    setDebug10Enabled(enabled)
    log(string.format(
        "DEBUG 10 %s at sync frame %d (sender slot %d)",
        enabled and "ON" or "OFF", frame, senderSlot))
end

local function getSync()
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" or
       type(sync.Start) ~= "function" or type(sync.IsActive) ~= "function" or
       type(sync.GetPeerCount) ~= "function" or type(sync.Send) ~= "function" then
        return nil
    end

    if initializationFailed then
        return nil
    end

    if not registered then
        local port, registerError = sync.Register(
            SYNC_ID, SYNC_VERSION, onSyncOperation)
        if port == nil then
            initializationFailed = true
            initializationError = tostring(registerError)
            log("Isaac.Sync.Register failed: " .. initializationError)
            return nil
        end

        syncPort = port
        registered = true
        log("Isaac.Sync registered on derived port " .. tostring(syncPort))
    end

    if not startRequested then
        local ok, startError = sync.Start()
        if not ok then
            initializationFailed = true
            initializationError = tostring(startError)
            log("Isaac.Sync.Start failed: " .. initializationError)
            return nil
        end

        startRequested = true
        log("Isaac.Sync Start requested")
    end

    return sync
end

function KToggleDebug10:OnPostUpdate()
    local sync = getSync()
    if sync == nil or not sync.IsActive() then
        activeSession = false
        return
    end

    if not activeSession then
        activeSession = true
        log("Isaac.Sync ACTIVE")
    end

    if not Input.IsButtonTriggered(Keyboard.KEY_K, 0) then
        return
    end

    -- Send an absolute target state instead of a toggle. If two peers press K
    -- on the same frame they send the same target instead of cancelling each
    -- other out with two toggles.
    local targetState = debug10Enabled and 0 or 1
    local targetFrame, sendError = sync.Send(
        syncPort, OPCODE_SET_DEBUG_10, targetState)
    if targetFrame == nil then
        log("Isaac.Sync.Send failed: " .. tostring(sendError))
        return
    end

    log(string.format(
        "Queued DEBUG 10 %s for frame %d",
        targetState == 1 and "ON" or "OFF", targetFrame))
end

local function renderShadowedText(text, x, y, red, green, blue)
    Isaac.RenderText(text, x + 1, y + 1, 0, 0, 0, 1)
    Isaac.RenderText(text, x, y, red, green, blue, 1)
end

function KToggleDebug10:OnPostRender()
    if debug10Enabled then
        renderShadowedText("DEBUG 10: ON", 16, 14, 0.25, 1, 0.25)
    else
        renderShadowedText("DEBUG 10: OFF", 16, 14, 1, 0.3, 0.3)
    end

    if initializationFailed then
        renderShadowedText(
            "SYNC: ERROR - " .. tostring(initializationError),
            16, 26, 1, 0.25, 0.25)
    elseif activeSession then
        renderShadowedText("SYNC: ACTIVE | K = TOGGLE", 16, 26, 0.25, 1, 0.25)
    else
        renderShadowedText("SYNC: WAITING | K LOCKED", 16, 26, 1, 0.85, 0.25)
    end
end

KToggleDebug10:AddCallback(
    ModCallbacks.MC_POST_UPDATE, KToggleDebug10.OnPostUpdate)
KToggleDebug10:AddCallback(
    ModCallbacks.MC_POST_RENDER, KToggleDebug10.OnPostRender)
