local mod = RegisterMod("Isaac Sync V2 M5-fixed Multi-Peer Smoke", 1)

local PORT = 0x1201
local registered = false
local failed = false
local activeSession = false
local activeCallbacks = 0
local localSubmissionOrdinal = 1
local expectedPayload = {}
local handled = {}
local playerIndexBySlot = {}
local frozenPeerCount = nil
local unavailableChecked = false

local function fail(message)
    failed = true
    local text = "[IsaacSyncV2/M5-fixed] " .. tostring(message)
    Isaac.DebugString(text)
    error(text)
end

local function expectNilError(value, err, label)
    if value ~= nil or type(err) ~= "string" or err == "" then
        fail(label .. " did not return nil, error")
    end
end

local function validateMappingContract(sync)
    local value, err = sync.GetPlayerIndexForSlot()
    expectNilError(value, err, "missing senderSlot")
    value, err = sync.GetPlayerIndexForSlot(0, 1)
    expectNilError(value, err, "extra senderSlot")
    value, err = sync.GetPlayerIndexForSlot("0")
    expectNilError(value, err, "string senderSlot")
    value, err = sync.GetPlayerIndexForSlot(0.5)
    expectNilError(value, err, "float senderSlot")
    value, err = sync.GetPlayerIndexForSlot(-1)
    expectNilError(value, err, "negative senderSlot")
    value, err = sync.GetPlayerIndexForSlot(frozenPeerCount)
    expectNilError(value, err, "high senderSlot")
end

local function readFrozenMapping(sync)
    frozenPeerCount = sync.GetPeerCount()
    if type(frozenPeerCount) ~= "number" or math.type(frozenPeerCount) ~= "integer" or
       frozenPeerCount < 2 or frozenPeerCount > 4 then
        fail("invalid frozen peer count " .. tostring(frozenPeerCount))
    end

    local seenPlayers = {}
    playerIndexBySlot = {}
    for slot = 0, frozenPeerCount - 1 do
        local playerIndex, mappingError = sync.GetPlayerIndexForSlot(slot)
        if type(playerIndex) ~= "number" or math.type(playerIndex) ~= "integer" or
           playerIndex < 0 or playerIndex >= frozenPeerCount then
            fail("invalid mapping for slot " .. slot .. ": " .. tostring(mappingError))
        end
        if seenPlayers[playerIndex] then
            fail("mapping is not a bijection at player " .. playerIndex)
        end
        seenPlayers[playerIndex] = true
        playerIndexBySlot[slot] = playerIndex
        if Isaac.GetPlayer(playerIndex) == nil then
            fail("Isaac.GetPlayer failed for mapped player " .. playerIndex)
        end
    end

    local localSlot = sync.GetLocalSlot()
    if type(localSlot) ~= "number" or math.type(localSlot) ~= "integer" or
       localSlot < 0 or localSlot >= frozenPeerCount or
       playerIndexBySlot[localSlot] == nil then
        fail("invalid local slot mapping " .. tostring(localSlot))
    end

    validateMappingContract(sync)
    local parts = {}
    for slot = 0, frozenPeerCount - 1 do
        parts[#parts + 1] = "slot" .. slot .. "->player" .. playerIndexBySlot[slot]
    end
    Isaac.DebugString("[IsaacSyncV2/M5-fixed] ACTIVE mapping " .. table.concat(parts, ", "))
end

local function beginActiveSession(sync)
    readFrozenMapping(sync)
    activeCallbacks = 0
    localSubmissionOrdinal = 1
    expectedPayload = {}
    handled = {}
    for slot = 0, frozenPeerCount - 1 do
        expectedPayload[slot] = 1
        handled[slot] = 0
    end
end

local function handler(senderSlot, opcode, payload, frame)
    local peerCount = Isaac.Sync.GetPeerCount()
    if peerCount ~= frozenPeerCount then fail("peer count changed during ACTIVE") end
    if type(senderSlot) ~= "number" or math.type(senderSlot) ~= "integer" or
       senderSlot < 0 or senderSlot >= peerCount then
        fail("invalid sender slot " .. tostring(senderSlot))
    end
    if Isaac.Sync.GetPlayerIndexForSlot(senderSlot) ~= playerIndexBySlot[senderSlot] then
        fail("player mapping changed during ACTIVE for slot " .. senderSlot)
    end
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
        Isaac.DebugString("[IsaacSyncV2/M5-fixed] slot " .. senderSlot ..
            " / player " .. playerIndexBySlot[senderSlot] .. " dispatched " ..
            handled[senderSlot] .. " operations through frame " .. frame)
    end
end

function mod:PostUpdate()
    if failed then return end
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" or
       type(sync.Start) ~= "function" or type(sync.IsActive) ~= "function" or
       type(sync.GetLocalSlot) ~= "function" or type(sync.GetPeerCount) ~= "function" or
       type(sync.GetPlayerIndexForSlot) ~= "function" or type(sync.Send) ~= "function" then
        activeSession = false
        return
    end

    if not unavailableChecked and sync.GetPeerCount() == nil then
        local count = select("#", sync.GetPlayerIndexForSlot(0))
        local value = sync.GetPlayerIndexForSlot(0)
        if count ~= 1 or value ~= nil then
            fail("unfrozen mapping must return one nil")
        end
        unavailableChecked = true
    end

    if not registered then
        local ok, registerError = sync.Register(
            "dev.isaacsync.v2.m5-fixed-multipeer-smoke", 1, PORT, handler)
        if not ok then fail(registerError or "Register failed") end
        local started, startError = sync.Start()
        if not started then fail(startError or "Start failed") end
        registered = true
        Isaac.DebugString("[IsaacSyncV2/M5-fixed] Register/Start requested")
        return
    end

    if not sync.IsActive() then
        activeSession = false
        frozenPeerCount = nil
        playerIndexBySlot = {}
        return
    end
    if not activeSession then
        beginActiveSession(sync)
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
