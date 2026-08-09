local mod = RegisterMod("Isaac Sync V2 M6 Typed Payload Smoke", 1)

local SYNC_ID = "dev.isaacsync.v2.m6-typed-payload-smoke"
local EXPECTED_PORT = 57458
local registered = false
local failed = false
local activeSession = false
local invalidPayloadsChecked = false
local activeCallbacks = 0
local port = nil
local localSubmissionOrdinal = 1
local expectedOrdinal = {}
local integerHandled = {}
local floatHandled = {}
local playerIndexBySlot = {}
local frozenPeerCount = nil
local unavailableChecked = false

local function fail(message)
    failed = true
    local text = "[IsaacSyncV2/M6] " .. tostring(message)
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
        if seenPlayers[playerIndex] then fail("mapping is not a bijection") end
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
end

local function beginActiveSession(sync)
    readFrozenMapping(sync)
    activeCallbacks = 0
    localSubmissionOrdinal = 1
    expectedOrdinal = {}
    integerHandled = {}
    floatHandled = {}
    for slot = 0, frozenPeerCount - 1 do
        expectedOrdinal[slot] = 1
        integerHandled[slot] = 0
        floatHandled[slot] = 0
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
        fail("player mapping changed for slot " .. senderSlot)
    end
    if type(frame) ~= "number" or math.type(frame) ~= "integer" then
        fail("frame is not an integer")
    end
    local ordinal = expectedOrdinal[senderSlot]
    if ordinal % 2 == 1 then
        if opcode ~= 1 or math.type(payload) ~= "integer" or payload ~= ordinal then
            fail("invalid Int32 operation for slot " .. senderSlot .. " ordinal " .. ordinal)
        end
        integerHandled[senderSlot] = integerHandled[senderSlot] + 1
        if integerHandled[senderSlot] % 100 == 0 then
            Isaac.DebugString("[IsaacSyncV2/M6] slot " .. senderSlot ..
                " / player " .. playerIndexBySlot[senderSlot] .. " dispatched " ..
                integerHandled[senderSlot] .. " Int32 operations through frame " .. frame)
        end
    else
        if opcode ~= 2 or math.type(payload) ~= "float" or payload ~= ordinal + 0.5 then
            fail("invalid Float64 operation for slot " .. senderSlot .. " ordinal " .. ordinal)
        end
        floatHandled[senderSlot] = floatHandled[senderSlot] + 1
        if floatHandled[senderSlot] % 100 == 0 then
            Isaac.DebugString("[IsaacSyncV2/M6] slot " .. senderSlot ..
                " / player " .. playerIndexBySlot[senderSlot] .. " dispatched " ..
                floatHandled[senderSlot] .. " Float64 operations through frame " .. frame)
        end
    end
    expectedOrdinal[senderSlot] = ordinal + 1
end

local function verifyInvalidFloatsDoNotOccupyTarget(sync)
    local value, err = sync.Send(port, 0x7FFD, 0 / 0)
    expectNilError(value, err, "NaN Send")
    value, err = sync.Send(port, 0x7FFE, math.huge)
    expectNilError(value, err, "+Infinity Send")
    value, err = sync.Send(port, 0x7FFF, -math.huge)
    expectNilError(value, err, "-Infinity Send")
    invalidPayloadsChecked = true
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
        if count ~= 1 or value ~= nil then fail("unfrozen mapping must return one nil") end
        unavailableChecked = true
    end
    if not registered then
        local registerError
        port, registerError = sync.Register(SYNC_ID, 1, handler)
        if port == nil then fail(registerError or "Register failed") end
        if type(port) ~= "number" or math.type(port) ~= "integer" or
           port < 1 or port > 65535 then
            fail("Register returned invalid derived port " .. tostring(port))
        end
        if port ~= EXPECTED_PORT then
            fail("Register returned unexpected derived port " .. port ..
                "; expected " .. EXPECTED_PORT)
        end
        local started, startError = sync.Start()
        if not started then fail(startError or "Start failed") end
        registered = true
        Isaac.DebugString("[IsaacSyncV2/M6] Register returned derived port " .. port ..
            "; Start requested")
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
    if not invalidPayloadsChecked then verifyInvalidFloatsDoNotOccupyTarget(sync) end
    activeCallbacks = activeCallbacks + 1
    if activeCallbacks % 3 ~= 0 and localSubmissionOrdinal ~= 1 then return end
    local opcode = localSubmissionOrdinal % 2 == 1 and 1 or 2
    local payload = opcode == 1 and localSubmissionOrdinal or localSubmissionOrdinal + 0.5
    local target, sendError = sync.Send(port, opcode, payload)
    if target == nil then fail(sendError or "Send failed") end
    if type(target) ~= "number" or math.type(target) ~= "integer" then
        fail("Send returned a non-integer target")
    end
    localSubmissionOrdinal = localSubmissionOrdinal + 1
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, mod.PostUpdate)
