local activity = require("./activity.luau")
local data, lastSeen, seats, leaveAt
local path, previous, reading
local nextLease, nextRead = 0, 0
local panelId = "trev/blast-activity:panel"
local function showPanel()
    noctalia.togglePanel(panelId)
end

function onClick()
    activity.run(data, "open")
end

function onRightClick()
    showPanel()
end

local function avatar(chat)
    local tip = activity.title(chat)
    if not chat.direct and #chat.lines > 0 then tip ..= "\n" .. table.concat(chat.lines, "\n") end
    local props = {
        key = chat.id, width = 23, height = 23, radius = 12, tooltip = tip,
        onHover = "onHover", onClick = function() activity.run(data, chat.id) end,
        border = if chat.mentions > 0 then "primary" else "outline_variant", borderWidth = 1,
    }
    if chat.avatar ~= "" then
        props.path = chat.avatar
        props.fit = "cover"
        return ui.image(props)
    end
    local name = string.gsub(chat.title, "^[#&!+]+", "")
    local initial = string.match(name, "^[%z\1-\127\194-\244][\128-\191]*") or "#"
    props.fill = if chat.mentions > 0 then "primary_container" else "surface_container_high"
    props.align, props.justify = "center", "center"
    return ui.row(props, { ui.label({ text = string.upper(initial), fontSize = 12, fontWeight = "bold",
        color = if chat.mentions > 0 then "on_primary_container" else "on_surface" }) })
end

local function render()
    local group = if barWidget.isVertical() then ui.column else ui.row
    local children = {}
    if seats and data then
        local visible = 0
        local byId = {}
        for _, chat in ipairs(data.chats) do byId[chat.id] = chat end
        for i = #seats, 1, -1 do
            local chat = byId[seats[i]]
            if chat then
                table.insert(children, avatar(chat))
                visible += 1
            else
                table.insert(children, ui.box({ key = seats[i], width = 23, height = 23 }))
            end
        end
        if data.total > visible then
            table.insert(children, 1, ui.row({ key = "more", align = "center", paddingH = 2,
                onClick = showPanel, onHover = "onHover", tooltip = "Show all unread chats" }, {
                ui.label({ text = if data.total - visible > 99 then "99+" else `+{data.total - visible}`, fontSize = 11 }),
            }))
        end
    end
    local badge = { ui.glyph({ name = "messages", size = 17 }) }
    if data and (data.total > 0 or data.mentions > 0) then
        local count = if data.mentions > 0 then data.mentions else data.total
        local text = if count > 99 then "99+" else tostring(count)
        table.insert(badge, ui.label({ text = if data.mentions > 0 then "@" .. text else text,
            fontWeight = "bold", fontSize = 12, color = "primary" }))
    end
    table.insert(children, group({ key = "blast", align = "center", gap = 3,
        onHover = "onHover", tooltip = activity.summary(data) }, badge))
    barWidget.render(group({ align = "center", gap = 5 }, children))
end

function onHover(state)
    if state == true or state == "true" then
        if leaveAt then
            leaveAt = nil
            noctalia.setUpdateInterval(300)
        end
        if seats or not data or data.total == 0 then return end
        seats = {}
        for i = 1, math.min(3, #data.chats) do seats[i] = data.chats[i].id end
        render()
    elseif seats then
        leaveAt = noctalia.nowMs() + 250
        noctalia.setUpdateInterval(80)
    end
end

local function clear()
    if not data then return end
    data, lastSeen, seats, leaveAt, previous = nil, nil, nil, nil, nil
    noctalia.state.set("activity", {})
    noctalia.setUpdateInterval(300)
    render()
end

local function valid(frame)
    if type(frame.session) ~= "string" or #frame.session ~= 36 or type(frame.chats) ~= "table"
        or #frame.chats > 128 or type(frame.total) ~= "number" or frame.total < #frame.chats
        or type(frame.unread) ~= "number" or type(frame.mentions) ~= "number" then return false end
    for _, chat in ipairs(frame.chats) do
        if type(chat) ~= "table" or type(chat.id) ~= "string" or #chat.id ~= 36
            or type(chat.title) ~= "string" or type(chat.network) ~= "string"
            or type(chat.direct) ~= "boolean" or type(chat.unread) ~= "number" or type(chat.mentions) ~= "number"
            or type(chat.avatar) ~= "string" or (chat.avatar ~= "" and string.sub(chat.avatar, 1, 1) ~= "/")
            or type(chat.lines) ~= "table" or #chat.lines > (if chat.direct then 0 else 3) then return false end
        for _, line in ipairs(chat.lines) do if type(line) ~= "string" then return false end end
    end
    return true
end

local function lease()
    local session = if data then data.session else ""
    if noctalia.writeFile(path .. ".widget", "blast-activity/1 " .. session) then
        nextLease = noctalia.nowMs() + 1500
    end
end

local function refresh(raw, stamp)
    reading = false
    local current = noctalia.fileInfo(path)
    if not current or math.abs(current.mtime * 1000 - stamp) >= 1 or not raw or #raw > 61440
        or not activity.fresh(stamp) then return clear() end
    if previous ~= raw then
        local frame = noctalia.json.decode(raw)
        if type(frame) ~= "table" or frame.v ~= 1 or not valid(frame) then return clear() end
        local changed = not data or data.session ~= frame.session
        if changed or frame.total == 0 then seats = nil end
        data, previous = frame, raw
        if changed then lease() end
        lastSeen = stamp
        noctalia.state.set("seen", stamp)
        noctalia.state.set("activity", data)
        render()
    elseif lastSeen ~= stamp then
        lastSeen = stamp
        noctalia.state.set("seen", stamp)
    end
end

function update()
    local now = noctalia.nowMs()
    if data and not activity.fresh(lastSeen) then clear() end
    if leaveAt and now >= leaveAt then
        seats, leaveAt = nil, nil
        noctalia.setUpdateInterval(300)
        render()
    end
    if not path then return end
    if now >= nextLease then lease() end
    if reading or now < nextRead then return end
    nextRead = now + 240
    local info = noctalia.fileInfo(path)
    if not info or info.isDir or info.size > 61440 or not activity.fresh(info.mtime * 1000) then
        return clear()
    end
    local stamp = math.floor(info.mtime * 1000)
    if lastSeen ~= stamp then
        reading = noctalia.readFileAsync(path, function(raw) refresh(raw, stamp) end)
    end
end

noctalia.setUpdateInterval(300)
render()
noctalia.runAsync({ "blastirc", "--activity-path" }, function(result)
    if result.exitCode ~= 0 or result.stdoutTruncated or result.timedOut then return end
    path = string.match(result.stdout, "^(/[^%c]+)%s*$")
    if path then update() end
end)
