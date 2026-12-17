local activity = require("./activity.luau")
local opened, online = false, false
local confirming, pending, notice

local function current()
    local data = noctalia.state.get("activity")
    if data and data.session and activity.fresh(noctalia.state.get("seen")) then return data end
    return nil
end

local function canReadAll(data)
    return data ~= nil and data.readAll ~= nil and data.readAll.chats > 0
end

local function syncReadAll(data)
    if pending then
        if not data or data.session ~= pending.session then
            pending, notice = nil, nil
        elseif data.readAll and data.readAll.requestId > pending.requestId then
            pending = nil
            if data.readAll.success then
                confirming, notice = nil, "All chats marked as read"
            else
                notice = "Some chats could not be marked as read."
            end
        elseif noctalia.nowMs() >= pending.expires then
            pending, notice = nil, "BlastIRC didn’t confirm the change."
        end
    end
    if confirming and (not data or data.session ~= confirming or (not pending and not canReadAll(data))) then
        confirming = nil
    end
end

local render

local function confirmReadAll()
    local data = current()
    syncReadAll(data)
    if pending or not confirming or not canReadAll(data) then return end
    local request = { session = data.session, requestId = data.readAll.requestId, expires = noctalia.nowMs() + 5000 }
    pending, notice = request, nil
    local function failed()
        if pending ~= request then return end
        pending, notice = nil, "Could not send Mark all as read to BlastIRC."
        render()
    end
    if not noctalia.runAsync({ "blastirc", "--activity-action", request.session, "read-all" }, function(result)
        if result.exitCode ~= 0 or result.timedOut then failed() end
    end) then
        failed()
    else
        render()
    end
end

render = function()
    if not opened then return end
    local data = current()
    online = data ~= nil
    syncReadAll(data)
    local function run(action)
        activity.run(data, action)
        panel.close()
    end
    local children = {
        ui.row({ align = "center", gap = 8 }, {
            activity.logo(data, 20),
            ui.button({ text = "Blast Activity", glyph = "external-link", fontSize = 16, glyphSize = 14,
                variant = "ghost", controlSize = "sm", tooltip = "View the plugin on GitHub",
                onClick = function()
                    noctalia.runAsync({ "xdg-open", "https://github.com/trevarj/BlastIRC/tree/main/blast-activity" })
                end }),
            ui.spacer({ flexGrow = 1 }),
            ui.button({ glyph = "x", variant = "ghost", tooltip = "Close", onClick = function() panel.close() end }),
        }),
        ui.label({ text = activity.summary(data), color = "on_surface_variant" }),
    }
    if notice then
        table.insert(children, ui.label({ text = notice, color = "on_surface_variant" }))
    end
    if confirming or pending then
        table.insert(children, ui.label({ text = if pending then "Marking chats as read…" else "Mark all chats as read?",
            fontWeight = "semibold" }))
        table.insert(children, ui.label({ text = "All networks in this profile, including DMs, muted and archived chats.",
            color = "on_surface_variant", maxWidth = 340, maxLines = 2 }))
        table.insert(children, ui.row({ justify = "end", gap = 8 }, {
            ui.button({ text = "Cancel", variant = "ghost", enabled = not pending, onClick = function()
                confirming, notice = nil, nil
                render()
            end }),
            ui.button({ text = "Mark all as read", glyph = "checks", variant = "primary",
                enabled = not pending, onClick = confirmReadAll }),
        }))
        panel.render(ui.column({ gap = 8 }, children))
        return
    end
    table.insert(children, ui.button({ text = "Open BlastIRC", onClick = function() run("open") end }))
    table.insert(children, ui.button({ text = "Jump to next mention", enabled = online and data.mentions > 0,
        onClick = function() run("mention") end }))
    table.insert(children, ui.button({ text = "Mark all as read", glyph = "checks",
        enabled = canReadAll(data), onClick = function()
            local fresh = current()
            if not pending and canReadAll(fresh) then
                confirming, notice = fresh.session, nil
                render()
            end
        end }))
    if data and #data.chats > 0 then
        local rows = {}
        for _, chat in ipairs(data.chats) do
            table.insert(rows, ui.button({ key = chat.id, text = activity.title(chat), variant = "ghost",
                contentAlign = "start", tooltip = `Open {chat.title} on {chat.network}`,
                onClick = function() run(chat.id) end }))
        end
        table.insert(children, ui.scroll({ height = math.min(182, #rows * 40), gap = 2 }, rows))
        if data.total > #rows then
            table.insert(children, ui.label({ text = `Open BlastIRC for {data.total - #rows} more chats` }))
        end
    end
    table.insert(children, ui.button({ text = "Quit BlastIRC", enabled = online, variant = "outline",
        onClick = function() run("quit") end }))
    panel.render(ui.column({ gap = 8 }, children))
end

function onOpen()
    opened = true
    local intent = noctalia.state.get("readAllIntent")
    if intent then
        noctalia.state.set("readAllIntent", false)
        local data = current()
        if canReadAll(data) and intent.session == data.session and noctalia.nowMs() < intent.expires then
            confirming = data.session
        end
    end
    panel.setWantsSecondTicks(true)
    render()
end

function onClose()
    opened = false
    confirming, notice = nil, nil
end

function update()
    if pending or (online and not activity.fresh(noctalia.state.get("seen"))) then render() end
end

noctalia.state.watch("activity", render)
