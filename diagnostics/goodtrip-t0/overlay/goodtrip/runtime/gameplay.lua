local Gameplay = {}

local function travelOptions(config)
    return {
        fastTransition = config:get("FastTransition") == true,
        teleportAnimation = config:get("TeleportAnimation") == true,
        fairTripTime = config:get("FairTripTime") == true,
    }
end

local function isSecretLike(room, snapshot)
    return room and (room.type == 7 or (room.type == 8 and snapshot.greedMode))
end

local function neighborTargetEligible(snapshot, target)
    if target == nil or (target.displayFlags or 0) & 1 == 0 then return false end
    if (target.visitedCount or 0) > 0 and target.clear then return true end
    if target.type == 1 or target.type == 5 or target.type == 6 or target.type == 13 then
        return true
    end
    local freeShopOrTreasure = (snapshot.stage == 1 and not snapshot.repentanceStage) or
        snapshot.mirror == true
    return freeShopOrTreasure and
        (target.type == 2 or (target.type == 4 and not snapshot.greedMode))
end

Gameplay.neighborTargetEligible = neighborTargetEligible

function Gameplay.new(deps)
    local queuedActions = {}
    local keyboardSelectionActive = false
    local localMapHeld = false
    local lastOnlineRoster = false
    local controlLocks = {}
    local controlledEntities = {}
    local instance = {}

    local function queue(action)
        queuedActions[#queuedActions + 1] = action
    end

    local function controlledPlayer()
        local syncedIndex = deps.syncSession:getLocalPlayerIndex()
        if syncedIndex ~= nil then return deps.game:getPlayer(syncedIndex) end
        return deps.game:getPrimaryPlayer()
    end

    local function acquireControlLock(key, player)
        if controlLocks[key] ~= nil then return end
        local entities = {}
        for _, entity in ipairs(deps.game:getControlGroup(player)) do
            if deps.game:isPlayerAvailable(entity) then
                local entry = controlledEntities[entity]
                if entry == nil then
                    entry = {
                        original = deps.game:getControlsEnabled(entity),
                        references = 0,
                    }
                    controlledEntities[entity] = entry
                    deps.game:setControlsEnabled(entity, false)
                end
                entry.references = entry.references + 1
                entities[#entities + 1] = entity
            end
        end
        controlLocks[key] = entities
    end

    local function releaseControlLock(key)
        local entities = controlLocks[key]
        if entities == nil then return end
        controlLocks[key] = nil
        for _, entity in ipairs(entities) do
            local entry = controlledEntities[entity]
            if entry ~= nil then
                entry.references = entry.references - 1
                if entry.references <= 0 then
                    if deps.game:isPlayerAvailable(entity) then
                        deps.game:setControlsEnabled(entity, entry.original)
                    end
                    controlledEntities[entity] = nil
                end
            end
        end
    end

    function instance:resetMapControls()
        for entity, entry in pairs(controlledEntities) do
            if deps.game:isPlayerAvailable(entity) then
                deps.game:setControlsEnabled(entity, entry.original)
            end
        end
        controlLocks = {}
        controlledEntities = {}
    end

    function instance:applySyncedMapHeld(command)
        local key = "sync:" .. tostring(command.playerIndex)
        if command.held then
            acquireControlLock(key, deps.game:getPlayer(command.playerIndex))
        else
            releaseControlLock(key)
        end
    end

    local function targetRoom(gid)
        return deps.floor:roomByGrid(gid) or deps.floor:roomBySafe(gid)
    end

    local function requestTeleport(gid)
        if gid == nil or gid == -99 or not deps.teleportAdapter:isReady() then
            queue({ kind = "failure" })
            return false
        end
        local result = deps.coordinator:request({ gid = gid, travel = travelOptions(deps.config) })
        if not result.accepted then queue({ kind = "failure" }) end
        return result.accepted
    end

    local function rebuildFloor()
        local snapshot = deps.floor:rebuild()
        deps.mapController:prepare(snapshot)
        return snapshot
    end

    function instance:evaluateTeleport(gid)
        local snapshot = deps.floor:getSnapshot()
        local graph = deps.floor:getGraph()
        local current = deps.floor:currentRoom()
        local targetRequired = gid ~= false
        local target = targetRequired and targetRoom(gid) or nil
        local reachable = nil
        if current and deps.config:get("FairTripPath") then
            reachable = graph:reachableFrom(current.safeIndex,
                function(room) return room.clear == true end)
        end
        local neighborAllowed = false
        if target and deps.config:get("AllowNeighborRoom") and
            neighborTargetEligible(snapshot, target) then
            for _, neighborSafeIndex in ipairs(graph:neighbors(target.safeIndex)) do
                local neighbor = graph:roomBySafe(neighborSafeIndex)
                if neighbor and (neighbor.displayFlags or 0) & 1 ~= 0 and
                    (neighbor.visitedCount or 0) > 0 and neighbor.clear and
                    (reachable == nil or reachable[neighbor.safeIndex]) then
                    neighborAllowed = true
                    break
                end
            end
        end
        local currentRequiresOpenDoor = current and
            (current.type == 6 or current.type == 11) or false
        return deps.policy:evaluate({
            gid = gid,
            followCurseOfLost = deps.config:get("FollowCurseOfLost") == true,
            hasCurseOfLost = deps.game:hasCurseOfLost(),
            debugBypass = false,
            currentExists = current ~= nil,
            currentClear = current and current.clear == true or false,
            currentRequiresOpenDoor = currentRequiresOpenDoor,
            currentHasOpenDoor = not currentRequiresOpenDoor or deps.game:currentRoomHasOpenDoor(),
            targetRequired = targetRequired,
            targetExists = target ~= nil,
            targetIsCurrent = current and target and current.listIndex == target.listIndex or false,
            allowNeighborRoom = deps.config:get("AllowNeighborRoom") == true,
            targetVisited = target and (target.visitedCount or 0) > 0 or false,
            targetClear = target and target.clear == true or false,
            fairTripPath = deps.config:get("FairTripPath") == true,
            targetReachable = target and (reachable == nil or reachable[target.safeIndex]) or false,
            neighborAllowed = neighborAllowed,
        })
    end

    function instance:validateTeleportCommand(command)
        command.targetPlayer = command.targetPlayer or controlledPlayer()
        local decision = self:evaluateTeleport(command.gid)
        if not decision.allowed then return { ok = false, reason = decision.reason } end
        return deps.teleportAdapter:validate(command)
    end

    function instance:dispatchTeleportIntent(intent)
        if deps.syncSession:allowsLocalTeleport() then
            intent.targetPlayer = controlledPlayer()
            return deps.executor:execute(intent)
        end
        local submitted = deps.syncSession:submit(intent)
        if not submitted.ok then
            deps.notice:push("Online teleport sync is not ready; please wait for Isaac.Sync.", 180, "sync")
            deps.teleportAdapter:fail()
        end
        return submitted
    end

    function instance:isTeleportCooldownReady()
        return deps.teleportAdapter:isReady()
    end

    function instance:notifyTeleportFailure()
        deps.teleportAdapter:fail()
    end

    function instance:onConfigLoaded()
        deps.mapController:applyConfig()
        if not deps.mapController:getState().enabled then keyboardSelectionActive = false end
    end

    function instance:onConfigChanged()
        deps.mapController:applyConfig()
        deps.mapController:prepare(deps.floor:getSnapshot())
        if not deps.mapController:getState().enabled then keyboardSelectionActive = false end
    end

    function instance:getPersistentState()
        local state = deps.mapController:getState()
        return { TopLeftX = state.position.x, TopLeftY = state.position.y }
    end

    function instance:onGameStarted()
        deps.trace:reset()
        keyboardSelectionActive = false
        localMapHeld = false
        lastOnlineRoster = false
        self:resetMapControls()
        deps.syncSession:resetSession()
        deps.floor:clear()
        deps.shortcuts:resetFloor()
        local snapshot = rebuildFloor()
        deps.mapController:setCursor(snapshot.currentGridIndex or snapshot.currentSafeIndex)
        if deps.hadOldGoodTrip then
            deps.notice:push("WARNING: Disable the old GoodTrip before using GoodTrip [Fixed].", 300, "old-mod")
        end
        if not deps.game:isRepentance() then
            deps.notice:push("WARNING: This mod only works for Repentance.", 300, "repentance")
        end
    end

    function instance:onMapMutation()
        keyboardSelectionActive = false
        rebuildFloor()
    end

    local function selectedGridIndex(frame)
        local state = deps.mapController:getState()
        if state.activeDevice == "keyboard" then return state.cursorGridIndex end
        local candidate
        if deps.config:get("GameMapCursor") then
            candidate = deps.mapAdapter:hitTest(frame.mouse)
        else
            candidate = deps.mapController:hitTest(frame.mouse,
                deps.floor:getSnapshot().mirror == true)
        end
        if targetRoom(candidate) then return candidate end
        return state.cursorGridIndex
    end

    local function queueShortcutInput(frame)
        queue({
            kind = "shortcut-input",
            input = {
                restartTriggered = frame.restartTriggered == true,
                lastRoomTriggered = frame.lastRoomTriggered == true,
                bookmarks = frame.bookmarks or {},
                clearBookmarks = frame.clearBookmarks == true,
            },
            selectedGridIndex = selectedGridIndex(frame),
        })
    end

    local function handleMapInput(frame, canTravel)
        local keyboardInput = frame.directionTriggered ~= nil or
            frame.directionPressed ~= nil or frame.quickDirection ~= nil
        deps.mapController:updateInputState({
            mouseMoved = frame.mouseMoved or frame.primaryMouseTriggered,
            keyboardActive = keyboardInput,
        })
        if frame.mouseMoved or frame.primaryMouseTriggered then
            keyboardSelectionActive = false
        end
        if frame.overlayTriggered then rebuildFloor() end

        if frame.overlayPressed and canTravel then
            local mirror = deps.floor:getSnapshot().mirror == true
            if deps.config:get("QuicklyOneRoomMove") and frame.quickDirection then
                local gid = deps.mapController:moveCursor(frame.quickDirection, {
                    mirror = mirror, fullCell = true,
                })
                requestTeleport(gid)
                keyboardSelectionActive = false
            else
                local fullCell = deps.config:get("FasterCursorMove") == true
                local direction = fullCell and frame.directionTriggered or frame.directionPressed
                if direction then
                    deps.mapController:moveCursor(direction, {
                        mirror = mirror, fullCell = fullCell,
                    })
                    keyboardSelectionActive = true
                end
            end
            queueShortcutInput(frame)
        end

        if frame.overlayReleased then
            local gid = deps.mapController:getState().cursorGridIndex
            local commit = keyboardSelectionActive and canTravel and targetRoom(gid) ~= nil and
                deps.teleportAdapter:isReady() and instance:evaluateTeleport(gid).allowed
            keyboardSelectionActive = false
            -- Releasing the map key commits selection, but the transition remains
            -- an Update-owned action just like mouse and shortcut requests.
            if commit then queue({ kind = "teleport", gridIndex = gid }) end
        end

        local state = deps.mapController:getState()
        local auxVisible = state.enabled and not deps.config:get("GameMapCursor") and
            canTravel and (frame.overlayPressed or state.pinned)
        if frame.primaryMouseTriggered then
            keyboardSelectionActive = false
            deps.mapController:updateInputState({ mouseMoved = true })
            local vanillaGid = deps.mapAdapter:hitTest(frame.mouse)
            if canTravel and targetRoom(vanillaGid) then
                requestTeleport(vanillaGid)
            elseif auxVisible then
                local control = deps.mapController:hitControl(frame.mouse)
                if control == "pin" then
                    deps.mapController:setPinned(not state.pinned)
                elseif control == "zoom" then
                    deps.mapController:cycleScale()
                    deps.mapController:prepare(deps.floor:getSnapshot())
                elseif control == "title" and not state.pinned then
                    deps.mapController:beginDrag(frame.mouse)
                else
                    local auxGid = deps.mapController:hitTest(frame.mouse,
                        deps.floor:getSnapshot().mirror == true)
                    if targetRoom(auxGid) then requestTeleport(auxGid) end
                end
            end
        end
        if deps.mapController:isDragging() then
            if frame.primaryMousePressed then
                deps.mapController:dragTo(frame.mouse)
            else
                local screen = deps.mapAdapter:getScreenSize()
                local trash = math.abs(frame.mouse.x - screen.x / 2) < 16 and
                    math.abs(frame.mouse.y - screen.y / 2) < 16
                deps.mapController:endDrag(screen)
                if trash then deps.config:set("KeyboardMapEnable", false) end
            end
        end
    end

    function instance:onPostRender()
        local frame = deps.input:captureFrame()
        local mapHeld = frame.overlayPressed == true
        deps.syncSession:setLocalMapHeld(mapHeld)
        if mapHeld ~= localMapHeld then
            localMapHeld = mapHeld
            queue({ kind = "local-map-held", held = mapHeld })
        end
        local canTravel = self:evaluateTeleport(false).allowed
        handleMapInput(frame, canTravel)
        local state = deps.mapController:getState()
        local gameCursor = nil
        local trashPosition, trashHot = nil, false
        if state.dragging then
            local screen = deps.mapAdapter:getScreenSize()
            trashPosition = { x = screen.x / 2, y = screen.y / 2 }
            trashHot = math.abs(frame.mouse.x - trashPosition.x) < 16 and
                math.abs(frame.mouse.y - trashPosition.y) < 16
        end
        if keyboardSelectionActive and state.cursorGridIndex ~= nil then
            gameCursor = deps.mapAdapter:cellToScreen(state.cursorGridIndex)
            if gameCursor then
                gameCursor.x = gameCursor.x + 2 * (gameCursor.scale or 1)
                gameCursor.y = gameCursor.y + 1.5 * (gameCursor.scale or 1)
            end
        end
        local selectionGridIndex = nil
        if keyboardSelectionActive then
            selectionGridIndex = state.cursorGridIndex
        elseif not deps.config:get("GameMapCursor") then
            selectionGridIndex = deps.mapController:hitTest(frame.mouse,
                deps.floor:getSnapshot().mirror == true)
        end
        local selectionAllowed = selectionGridIndex ~= nil and
            targetRoom(selectionGridIndex) ~= nil and
            self:evaluateTeleport(selectionGridIndex).allowed
        deps.mapRenderer:render(deps.mapController:buildViewModel(
            deps.floor:getSnapshot(), {
                canTravel = canTravel,
                overlayPressed = frame.overlayPressed,
                gameMapCursor = deps.config:get("GameMapCursor") == true,
                gameCursor = gameCursor,
                keyboardCursorActive = keyboardSelectionActive,
                selectionGridIndex = selectionGridIndex,
                selectionAllowed = selectionAllowed,
                trashPosition = trashPosition,
                trashHot = trashHot,
                redTreasureRooms = deps.game:hasTrinket(controlledPlayer(), 146),
            }))
    end

    function instance:onPostUpdate()
        deps.trace:onPostUpdate()
        deps.syncSession:update()
        local onlineRoster = deps.syncSession:hasOnlineRoster()
        if onlineRoster and not lastOnlineRoster then
            -- A direct single-player lock may predate roster discovery. The
            -- synchronized handler will reacquire the mapped player later.
            self:resetMapControls()
        end
        lastOnlineRoster = onlineRoster
        deps.teleportAdapter:tick()
        local player = controlledPlayer()
        for _, action in ipairs(queuedActions) do
            if action.kind == "shortcut-input" then
                local commands = deps.shortcuts:collect(action.input, {
                    fastRestartEnabled = deps.config:get("FastRestartEnable") == true,
                    lastRoomEnabled = deps.config:get("LastRoomShortcut") == true,
                    lastRoomGridIndex = deps.game:getLastRoomGridIndex(),
                    bookmarksEnabled = deps.config:get("AllowBookmarking") == true,
                    selectedGridIndex = action.selectedGridIndex,
                })
                for _, command in ipairs(commands) do queue(command) end
            elseif action.kind == "restart" then
                if deps.syncSession:hasOnlineRoster() then
                    deps.notice:push("Fast restart is disabled while an online roster is present.", 180, "sync")
                    deps.teleportAdapter:fail()
                else
                    deps.game:restart()
                end
            elseif action.kind == "teleport" then
                requestTeleport(action.gridIndex)
            elseif action.kind == "animate" then
                if not deps.syncSession:hasOnlineRoster() then deps.game:animate(player, action.happy) end
            elseif action.kind == "local-map-held" then
                if not deps.syncSession:hasOnlineRoster() then
                    if action.held then
                        acquireControlLock("local", player)
                    else
                        releaseControlLock("local")
                    end
                end
            elseif action.kind == "failure" then
                deps.teleportAdapter:fail()
            end
        end
        queuedActions = {}
        return deps.coordinator:update()
    end

    function instance:onNewRoom()
        keyboardSelectionActive = false
        local previousSnapshot = deps.floor:getSnapshot()
        local previous = deps.floor:currentRoom()
        deps.executor:onNewRoom()
        local snapshot = rebuildFloor()
        local current = deps.floor:currentRoom()
        deps.trace:onNewRoom()
        -- Secret-room routing is floor-scoped and learned only from actual transitions.
        if previous and current and previous.listIndex ~= current.listIndex then
            if isSecretLike(previous, previousSnapshot) or previous.type == 10 then
                deps.floor:recordSecretEntrance(previous.gridIndex, current.gridIndex)
            end
            if isSecretLike(current, snapshot) or current.type == 10 then
                deps.floor:recordSecretEntrance(current.gridIndex, previous.gridIndex)
            end
        end
        deps.mapController:setCursor(snapshot.currentGridIndex or snapshot.currentSafeIndex)
    end

    function instance:onNewLevel()
        keyboardSelectionActive = false
        deps.floor:resetFloorScopedState()
        deps.shortcuts:resetFloor()
        local snapshot = rebuildFloor()
        deps.mapController:setCursor(snapshot.currentGridIndex or snapshot.currentSafeIndex)
    end

    return instance
end

return Gameplay

