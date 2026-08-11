local Defaults = include("goodtrip.config.defaults")
local ConfigService = include("goodtrip.config.service")
local MCMAdapter = include("goodtrip.config.mcm_adapter")
local SaveAdapter = include("goodtrip.adapters.save_adapter")
local IsaacGameAdapter = include("goodtrip.adapters.isaac_game")
local GameContext = include("goodtrip.runtime.game_context")
local Lifecycle = include("goodtrip.runtime.lifecycle")
local NoticeService = include("goodtrip.ui.notices")
local Gameplay = include("goodtrip.runtime.gameplay")
local RoomGraph = include("goodtrip.rooms.graph")
local FloorState = include("goodtrip.rooms.floor_state")
local MapGeometry = include("goodtrip.map.geometry")
local MapProjection = include("goodtrip.map.projection")
local SyncProtocol = include("goodtrip.sync.protocol")
local IsaacSyncAdapter = include("goodtrip.sync.isaac_sync_adapter")
local SyncSession = include("goodtrip.sync.session")
local SyncTrace = include("goodtrip.sync.trace")
local TeleportPolicy = include("goodtrip.teleport.policy")
local TeleportExecutor = include("goodtrip.teleport.executor")
local TeleportCoordinator = include("goodtrip.teleport.coordinator")
local IsaacInputAdapter = include("goodtrip.adapters.isaac_input")
local InputController = include("goodtrip.input.controller")
local ShortcutService = include("goodtrip.input.shortcuts")
local MapController = include("goodtrip.map.controller")
local MapRenderer = include("goodtrip.map.renderer")
local IsaacFloorAdapter = include("goodtrip.adapters.isaac_floor")
local IsaacMapAdapter = include("goodtrip.adapters.isaac_map")
local IsaacTeleportAdapter = include("goodtrip.adapters.isaac_teleport")
local MinimapAdapter = include("goodtrip.integrations.minimap_api")
local DangerCautionAdapter = include("goodtrip.integrations.danger_caution")

local Application = {}

function Application.new(options)
    local mod = assert(options.mod, "Application requires the mod reference")
    local gameAdapter = IsaacGameAdapter.new()
    local notice = NoticeService.new(gameAdapter)
    local storage = SaveAdapter.new(mod)
    local config = ConfigService.new({
        defaults = Defaults,
        storage = storage,
        onError = function(message) notice:push(message, 300, "config") end,
    })
    local context = GameContext.new(gameAdapter)
    local danger = DangerCautionAdapter.new(function() return DangerCaution end)
    local minimap = MinimapAdapter.new(function() return MinimapAPI end)
    local floorSource = IsaacFloorAdapter.new({ config = config, danger = danger })
    local floor = FloorState.new({ source = floorSource, roomGraph = RoomGraph })
    local trace = SyncTrace.new({ floor = floor })
    local inputAdapter = IsaacInputAdapter.new()
    local inputController = InputController.new({ config = config, adapter = inputAdapter })
    local shortcuts = ShortcutService.new()
    local mapController = MapController.new({
        config = config, geometry = MapGeometry, projection = MapProjection,
    })
    local mapRenderer = MapRenderer.new({
        createSprite = function() return gameAdapter:createSprite() end,
        vector = function(x, y) return gameAdapter:vector(x, y) end,
        color = function(r, g, b, a) return Color(r, g, b, a, 0, 0, 0) end,
    })
    local mapAdapter = IsaacMapAdapter.new({
        config = config, floor = floor, geometry = MapGeometry, minimap = minimap,
    })
    local teleportAdapter = IsaacTeleportAdapter.new({
        config = config, floor = floor,
    })
    local runtime = nil
    local coordinator = nil
    local policy = TeleportPolicy.new()
    local executor = TeleportExecutor.new({
        validate = function(command)
            if command.fromSync then
                -- A local map-open refresh is not mirrored to the other endpoint.
                -- Refresh here so every peer validates RoomDescriptor.Clear from a
                -- snapshot captured while handling the same synchronized operation.
                floor:rebuild()
            end
            return runtime:validateTeleportCommand(command)
        end,
        prepare = function(command) return teleportAdapter:prepare(command) end,
        effects = teleportAdapter,
        trace = trace,
    })
    coordinator = TeleportCoordinator.new({
        evaluate = function(intent) return runtime:evaluateTeleport(intent.gid) end,
        dispatch = function(intent) return runtime:dispatchTeleportIntent(intent) end,
        onRejected = function() end,
        executor = executor,
    })
    local syncAdapter = IsaacSyncAdapter.new(function() return Isaac.Sync end)
    local syncSession = SyncSession.new({
        adapter = syncAdapter,
        protocol = SyncProtocol,
        trace = trace,
        notice = function(message) notice:push(message, 180, "sync") end,
        canSendIntent = function(intent)
            return runtime:evaluateTeleport(intent.gid).allowed and runtime:isTeleportCooldownReady()
        end,
        onSendFailure = function() runtime:notifyTeleportFailure() end,
        onSessionReset = function()
            trace:reset()
            runtime:resetMapControls()
        end,
        onOperation = function(command)
            if command.kind == "map-held" then
                runtime:applySyncedMapHeld(command)
                return { ok = true }
            end
            command.targetPlayer = gameAdapter:getPlayer(command.playerIndex)
            command.fromSync = true
            return coordinator:executeSynced(command)
        end,
    })
    runtime = Gameplay.new({
        config = config,
        game = gameAdapter,
        notice = notice,
        hadOldGoodTrip = options.hadOldGoodTrip,
        floor = floor,
        policy = policy,
        executor = executor,
        coordinator = coordinator,
        syncSession = syncSession,
        trace = trace,
        input = inputController,
        shortcuts = shortcuts,
        mapController = mapController,
        mapRenderer = mapRenderer,
        mapAdapter = mapAdapter,
        teleportAdapter = teleportAdapter,
    })
    config:onChanged(function(key, value)
        runtime:onConfigChanged(key, value)
    end)
    local lifecycle = Lifecycle.new({
        config = config,
        context = context,
        runtime = runtime,
    })
    local mcm = MCMAdapter.new({
        config = config,
        getMCM = function() return ModConfigMenu end,
        getInputHelper = function() return InputHelper end,
    })
    mcm:register()

    local instance = {}

    function instance:getConfig()
        return config:getTable()
    end

    function instance:registerCallbacks()
        mod:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, isContinued)
            lifecycle:onGameStarted(isContinued)
        end)
        mod:AddCallback(ModCallbacks.MC_PRE_GAME_EXIT, function()
            lifecycle:onPreGameExit()
        end)
        mod:AddCallback(ModCallbacks.MC_USE_ITEM, function(_, ...)
            return lifecycle:onMapMutation(...)
        end)
        mod:AddCallback(ModCallbacks.MC_USE_CARD, function(_, ...)
            return lifecycle:onMapMutation(...)
        end)
        mod:AddCallback(ModCallbacks.MC_USE_PILL, function(_, ...)
            return lifecycle:onMapMutation(...)
        end)
        mod:AddCallback(ModCallbacks.MC_POST_RENDER, function()
            lifecycle:onPostRender()
            notice:render()
        end)
        mod:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
            lifecycle:onPostUpdate()
        end)
        mod:AddCallback(ModCallbacks.MC_POST_NEW_ROOM, function()
            lifecycle:onNewRoom()
        end)
        mod:AddCallback(ModCallbacks.MC_POST_NEW_LEVEL, function()
            lifecycle:onNewLevel()
        end)
    end

    return instance
end

return Application
