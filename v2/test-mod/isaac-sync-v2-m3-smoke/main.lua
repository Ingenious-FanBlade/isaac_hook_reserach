local mod = RegisterMod("Isaac Sync V2 M3 Smoke", 1)

local started = false
local waitingPrinted = false
local lastState = ""
local wasActive = false

local function fail(message)
    error("Isaac Sync V2 M3 smoke: " .. tostring(message), 2)
end

local function forbiddenHandler(_frame, _opcode, _payload)
    fail("V2 M3 handler must not run")
end

local function update()
    local sync = Isaac and Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" then
        if not waitingPrinted then
            Isaac.DebugString("[IsaacSyncV2] waiting for Isaac.Sync API")
            waitingPrinted = true
        end
        return
    end

    if not started then
        Isaac.DebugString("[IsaacSyncV2] API ready")
        local registered, registerError = sync.Register(
            "dev.isaacsync.v2.m3-smoke", 1, 0x1201, forbiddenHandler)
        if not registered then fail(registerError or "Register failed") end
        Isaac.DebugString("[IsaacSyncV2] manifest registered")
        local requested, startError = sync.Start()
        if not requested then fail(startError or "Start failed") end
        Isaac.DebugString("[IsaacSyncV2] Start requested")
        started = true
    end

    local active = sync.IsActive()
    local slot = sync.GetLocalSlot()
    local state = (active and "ACTIVE" or "not-active") .. "/slot=" .. tostring(slot)
    if state ~= lastState then
        Isaac.DebugString("[IsaacSyncV2] " .. state)
        lastState = state
    end
    if wasActive and not active then
        Isaac.DebugString("[IsaacSyncV2] session ended")
    end
    wasActive = active
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, update)
