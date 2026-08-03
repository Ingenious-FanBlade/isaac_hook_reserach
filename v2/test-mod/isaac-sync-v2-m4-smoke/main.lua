local mod = RegisterMod("Isaac Sync V2 M4 Smoke", 1)

local PORT = 0x1201
local registered = false
local failed = false
local activeSession = false
local activeCallbacks = 0
local localSubmissionOrdinal = 1
local expectedPayload = { [0] = 1, [1] = 1 }
local handled = { [0] = 0, [1] = 0 }

local function fail(message)
    failed = true
    local text = "[IsaacSyncV2/M4] " .. tostring(message)
    Isaac.DebugString(text)
    error(text)
end

-- A graceful session end may intentionally discard a tail of future records.
-- The M4 runtime preserves Register/Start across the next Steam lobby, but a
-- smoke ordinal is meaningful only within one ACTIVE session.
local function beginActiveSession()
    activeCallbacks = 0
    localSubmissionOrdinal = 1
    expectedPayload = { [0] = 1, [1] = 1 }
    handled = { [0] = 0, [1] = 0 }
    Isaac.DebugString("[IsaacSyncV2/M4] ACTIVE session ordinal state reset")
end

local function handler(senderSlot, opcode, payload, frame)
    if senderSlot ~= 0 and senderSlot ~= 1 then fail("invalid sender slot") end
    if opcode ~= 1 then fail("unexpected opcode " .. tostring(opcode)) end
    if type(payload) ~= "number" or math.type(payload) ~= "integer" then
        fail("payload is not an integer")
    end
    if type(frame) ~= "number" or math.type(frame) ~= "integer" then
        fail("frame is not an integer")
    end
    if payload ~= expectedPayload[senderSlot] then
        fail("payload gap for slot " .. senderSlot .. ": expected " ..
             expectedPayload[senderSlot] .. ", got " .. payload)
    end
    expectedPayload[senderSlot] = payload + 1
    handled[senderSlot] = handled[senderSlot] + 1
    if handled[senderSlot] % 100 == 0 then
        Isaac.DebugString("[IsaacSyncV2/M4] slot " .. senderSlot ..
            " dispatched " .. handled[senderSlot] .. " operations through frame " .. frame)
    end
end

function mod:PostUpdate()
    if failed then return end
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" or
       type(sync.Send) ~= "function" then
        activeSession = false
        return
    end

    if not registered then
        local ok, registerError = sync.Register(
            "dev.isaacsync.v2.m4-smoke", 1, PORT, handler)
        if not ok then fail(registerError or "Register failed") end
        local started, startError = sync.Start()
        if not started then fail(startError or "Start failed") end
        registered = true
        Isaac.DebugString("[IsaacSyncV2/M4] Register/Start requested")
        return
    end

    if not sync.IsActive() then
        activeSession = false
        return
    end
    if not activeSession then
        beginActiveSession()
        activeSession = true
    end
    activeCallbacks = activeCallbacks + 1
    if activeCallbacks % 3 ~= 0 then return end
    local target, sendError = sync.Send(PORT, 1, localSubmissionOrdinal)
    if target == nil then fail(sendError or "Send failed") end
    if type(target) ~= "number" or math.type(target) ~= "integer" then
        fail("Send returned a non-integer target")
    end
    localSubmissionOrdinal = localSubmissionOrdinal + 1
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, mod.PostUpdate)
