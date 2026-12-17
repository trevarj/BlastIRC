local activity = require("./activity.luau")
local data, lastSeen, seats, hovered, leaveAt
local chats = {}
local progress, motion, interval = 0, nil, 300
local dark = noctalia.isDarkMode()
local badgeFill, badgeInk
local animation = noctalia.getSetting("shell.animation")
local vertical = barWidget.isVertical()
local group = if vertical then ui.column else ui.row
local size = 22
local path, previous, reading
local nextLease, nextRead = 0, 0
local previewAt, previewToken, previewId, previewLeaveAt
local transferMs = 260
local previewOwner = `{noctalia.nowMs()}:{math.random()}`
local previewSequence = 0
local readAllIntent
local actionsPanel = "trev/blast-activity:panel"

local function cancelPreview()
    previewAt, previewId, previewLeaveAt = nil, nil, nil
    if not previewToken then return end
    local active = noctalia.state.get("preview")
    if active and active.token == previewToken then noctalia.state.set("preview", false) end
    previewToken = nil
end

local function showPreview()
    local chat = chats[hovered]
    if not chat or chat.direct or not activity.fresh(lastSeen) then return end
    previewSequence += 1
    local token = `{previewOwner}:{previewSequence}`
    local id, session = chat.id, data.session
    previewToken, previewId = token, id
    -- A regular panel shares Noctalia's transient slot. Do not displace a menu on hover.
    noctalia.runAsync({ "noctalia", "msg", "status" }, function(result)
        if previewToken ~= token or hovered ~= id or not data or data.session ~= session
            or not chats[id] or chats[id].direct or not activity.fresh(lastSeen)
            or result.exitCode ~= 0 or result.stdoutTruncated or result.timedOut then return end
        local status = noctalia.json.decode(result.stdout)
        if type(status) ~= "table" or status.panelOpen ~= false or status.locked ~= false then return end
        noctalia.state.set("preview", { token = token, session = session, id = id })
        noctalia.togglePanel("trev/blast-activity:preview")
    end)
end

local function clearReadAllIntent()
    if not readAllIntent then return end
    local intent = noctalia.state.get("readAllIntent")
    if intent and intent.owner == previewOwner then noctalia.state.set("readAllIntent", false) end
    readAllIntent = nil
end

local function showPanel()
    if not data then return end
    cancelPreview()
    noctalia.state.set("readAllIntent", false)
    noctalia.togglePanel(actionsPanel)
end

local function showReadAll()
    if motion or progress ~= 1 or not data or not data.readAll or data.readAll.chats <= 0
        or not activity.fresh(lastSeen) then return end
    cancelPreview()
    readAllIntent = noctalia.nowMs() + 1000
    noctalia.state.set("readAllIntent", { owner = previewOwner, session = data.session, expires = readAllIntent })
    noctalia.togglePanel(actionsPanel)
end

local function readAllSeat()
    local active = progress == 1 and not motion
    return group({ key = "read-all", width = size, height = size, align = "center", justify = "center",
        gap = 3, opacity = math.clamp((progress - 0.85) / 0.15, 0, 1),
        onClick = if active then showReadAll else nil, onHover = if active then "onHover" else nil,
        tooltip = if active then "Mark all as read" else nil }, {
        ui.glyph({ name = "checks", size = 16, color = if hovered == "read-all" then "primary" else nil }),
        ui.box({ width = if vertical then 12 else 1, height = if vertical then 1 else 12,
            fill = "outline_variant" }),
    })
end

function onClick()
    if data then activity.run(data, "open") end
end

function onRightClick()
    showPanel()
end

local function avatar(chat, opacity)
    local props = {
        key = chat.id, width = size, height = size, radius = size / 2,
        tooltip = if chat.direct then activity.title(chat) else nil,
        onHover = "onHover", onClick = function()
            cancelPreview()
            activity.run(data, chat.id)
        end, opacity = opacity,
        border = if hovered == chat.id or chat.mentions > 0 then "primary" else "outline_variant",
        borderWidth = if hovered == chat.id then 2 else 1,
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

local function linearChannel(hex, start)
    local srgb = tonumber(string.sub(hex, start, start + 1), 16) / 255
    return if srgb <= 0.04045 then srgb / 12.92 else ((srgb + 0.055) / 1.055) ^ 2.4
end

local function badgePaletteChanged()
    if not data or (data.total <= 0 and data.mentions <= 0) then return false end
    local fill = noctalia.getColor(if data.mentions > 0 then "error" else "primary")
    if fill == badgeFill then return false end
    local luminance = 0.2126 * linearChannel(fill, 2) + 0.7152 * linearChannel(fill, 4)
        + 0.0722 * linearChannel(fill, 6)
    badgeFill = fill
    badgeInk = if (luminance + 0.05) ^ 2 >= 0.0525 then "#000000" else "#ffffff"
    return true
end

local function tray()
    local logoSize, cellWidth, cellHeight = 16, 22, 24
    local inset = (cellWidth - logoSize) / 2
    local children = { ui.row({ height = cellHeight, paddingV = inset, align = "start" }, {
        activity.logo(data, logoSize),
    }) }
    local mention = data.mentions > 0
    local count = data.total
    if mention or count > 0 then
        local text = if mention then "@" elseif count > 99 then "99+" else tostring(count)
        local wide = #text > 2
        local diameter = if mention then 10 else 6 + 2 * #text
        table.insert(children, ui.row({ key = "count", width = diameter,
            height = diameter, radius = diameter / 2, align = "center", justify = "center",
            translateY = if mention or wide then 0 else -2, fill = badgeFill }, {
            ui.label({ text = text, fontSize = if mention then 9 elseif wide then 6 else 7,
                fontWeight = "bold", baseline = "inkCentered", color = badgeInk }),
        }))
    end
    return ui.row({ key = "blast", width = cellWidth, height = cellHeight,
        paddingH = inset, gap = -logoSize - inset, align = "end",
        onHover = "onHover", tooltip = activity.summary(data) }, children)
end

local function render()
    if not data then return end
    local children = {}
    if seats and progress > 0 then
        local visible = 0
        for i = #seats, 1, -1 do
            local id = seats[i]
            local chat = chats[id]
            if chat then visible += 1 end
            if chat and progress > 0.5 then
                local opacity = math.clamp((progress - 0.45 - i * 0.05) * 3, 0, 1)
                table.insert(children, avatar(chat, opacity))
            else
                table.insert(children, ui.box({ key = id, width = size, height = size }))
            end
        end
        local extra = data.total - visible
        if extra > 0 then
            table.insert(children, 1, ui.row({ key = "more", width = size, height = size,
                align = "center", justify = "center", opacity = math.clamp(progress * 3 - 2, 0, 1),
                onClick = if progress > 2 / 3 then showPanel else nil, onHover = "onHover",
                tooltip = "Show all unread chats" }, {
                ui.label({ text = if extra > 99 then "99+" else `+{extra}`, fontSize = 11,
                    color = if hovered == "more" then "primary" else nil }),
            }))
        end
        if data.readAll and data.readAll.chats > 0 then
            table.insert(children, 1, readAllSeat())
        end
    end
    table.insert(children, tray())
    barWidget.render(group({ key = "strip", align = "center", gap = (size + 6) * progress - size }, children))
end

local function schedule()
    local ms = if motion then 16 elseif leaveAt or previewAt or previewLeaveAt then 55 else 300
    if interval == ms then return end
    interval = ms
    noctalia.setUpdateInterval(ms)
end

local function reveal(target)
    if target == 1 and not seats then
        seats = {}
        for i = 1, math.min(3, #data.chats) do seats[i] = data.chats[i].id end
    end
    local speed = animation and animation.speed or 1
    if not animation or animation.enabled == false or speed <= 0 or target == progress then
        motion, progress = nil, target
        if target == 0 then seats = nil end
    elseif not motion or motion.target ~= target then
        local duration = if target == 1 then 200 else 150
        motion = { start = noctalia.nowMs(), from = progress, target = target,
            duration = duration * math.abs(target - progress) / speed }
    end
    schedule()
end

function onConfigChanged()
    animation = noctalia.getSetting("shell.animation")
    if motion then
        local target = motion.target
        motion = nil
        reveal(target)
        render()
    end
end

noctalia.state.watch("previewPointer", function(pointer)
    if not previewToken then return end
    if pointer == previewToken then
        previewLeaveAt, leaveAt = nil, nil
    elseif hovered ~= previewId then
        previewLeaveAt = noctalia.nowMs() + transferMs
    end
    schedule()
end)

function onHover(state, key)
    key = key or "strip"
    local before = hovered
    if state == true or state == "true" then
        if before ~= key then
            local chat = chats[key]
            if key == previewId then
                previewLeaveAt = nil
            elseif chat or key == "more" or key == "read-all" then
                cancelPreview()
                if chat and not chat.direct then previewAt = noctalia.nowMs() + 450 end
            end
        end
        hovered, leaveAt = key, nil
        if data and data.total > 0 then reveal(1) end
    elseif hovered == key then
        hovered = nil
        local active = previewToken and noctalia.state.get("preview")
        if active and active.token == previewToken then
            if key == previewId and noctalia.state.get("previewPointer") ~= previewToken then
                previewLeaveAt = noctalia.nowMs() + transferMs
            end
        else
            cancelPreview()
            if seats then leaveAt = noctalia.nowMs() + 220 end
        end
    end
    schedule()
    if before ~= hovered and seats then render() end
end

local function updateBadge()
    badgePaletteChanged()
    barWidget.setTooltip(activity.summary(data) .. "\nClick to open BlastIRC · Right-click for actions")
    render()
end

local function clear()
    if not data then return end
    cancelPreview()
    clearReadAllIntent()
    data, lastSeen, seats, hovered, leaveAt, previous = nil, nil, nil, nil, nil, nil
    progress, motion, chats = 0, nil, {}
    schedule()
    barWidget.setVisible(false)
    barWidget.clearTooltip()
    noctalia.state.set("seen", 0)
    noctalia.state.set("activity", {})
end

local function uuid(value)
    if type(value) ~= "string" or #value ~= 36 then return false end
    local a, b, c, d, e = string.match(value, "^(%x+)%-(%x+)%-(%x+)%-(%x+)%-(%x+)$")
    return a ~= nil and #a == 8 and #b == 4 and #c == 4 and #d == 4 and #e == 12
end

local function valid(frame)
    if type(frame.session) ~= "string" or #frame.session ~= 36 or type(frame.chats) ~= "table"
        or #frame.chats > 128 or type(frame.total) ~= "number" or frame.total < #frame.chats
        or type(frame.unread) ~= "number" or type(frame.mentions) ~= "number" then return false end
    local readAll = frame.readAll
    if readAll ~= nil and (type(readAll) ~= "table" or type(readAll.chats) ~= "number"
        or readAll.chats < 0 or readAll.chats % 1 ~= 0 or type(readAll.requestId) ~= "number"
        or readAll.requestId < 0 or readAll.requestId % 1 ~= 0 or type(readAll.success) ~= "boolean") then return false end
    for _, chat in ipairs(frame.chats) do
        if type(chat) ~= "table" or type(chat.id) ~= "string" or #chat.id ~= 36
            or type(chat.title) ~= "string" or type(chat.network) ~= "string"
            or type(chat.direct) ~= "boolean" or type(chat.unread) ~= "number" or type(chat.mentions) ~= "number"
            or type(chat.avatar) ~= "string" or (chat.avatar ~= "" and string.sub(chat.avatar, 1, 1) ~= "/")
            or type(chat.lines) ~= "table" or #chat.lines > (if chat.direct then 0 else 3) then return false end
        for _, line in ipairs(chat.lines) do if type(line) ~= "string" then return false end end
        if chat.lineTargets ~= nil then
            if #chat.lines == 0 or type(chat.lineTargets) ~= "table" or #chat.lineTargets ~= #chat.lines then
                return false
            end
            for i = 1, #chat.lines do
                if not uuid(chat.lineTargets[i]) then return false end
            end
        end
        if chat.lineTimes ~= nil then
            if type(chat.lineTimes) ~= "table" or #chat.lineTimes ~= #chat.lines then return false end
            for i = 1, #chat.lines do
                local stamp = chat.lineTimes[i]
                if type(stamp) ~= "number" or stamp < 0 or stamp > 253402300799 or stamp % 1 ~= 0 then
                    return false
                end
            end
        end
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
        local appeared = not data
        local changed = appeared or data.session ~= frame.session
        data, previous = frame, raw
        if changed then
            cancelPreview()
            clearReadAllIntent()
            seats, motion, leaveAt, progress = nil, nil, nil, 0
            lease()
        end
        lastSeen = stamp
        noctalia.state.set("seen", stamp)
        noctalia.state.set("activity", data)
        chats = {}
        for _, chat in ipairs(data.chats) do
            chats[chat.id] = chat
        end
        if data.total == 0 then
            leaveAt = nil
            reveal(0)
        elseif hovered then
            reveal(1)
        end
        updateBadge()
        if appeared then barWidget.setVisible(true) end
    elseif lastSeen ~= stamp then
        lastSeen = stamp
        noctalia.state.set("seen", stamp)
    end
end

function update()
    local now = noctalia.nowMs()
    if readAllIntent and now >= readAllIntent then clearReadAllIntent() end
    if data and not activity.fresh(lastSeen) then clear() end
    if previewAt and now >= previewAt then
        previewAt = nil
        schedule()
        showPreview()
    end
    if previewLeaveAt and now >= previewLeaveAt then
        previewLeaveAt = nil
        if hovered ~= previewId and noctalia.state.get("previewPointer") ~= previewToken then
            cancelPreview()
            if seats and not hovered then leaveAt = now end
        end
        schedule()
    end
    local nextDark = noctalia.isDarkMode()
    local redraw = badgePaletteChanged() or dark ~= nextDark
    dark = nextDark
    if leaveAt and now >= leaveAt then
        leaveAt = nil
        reveal(0)
        redraw = true
    end
    if motion then
        local t = math.clamp((now - motion.start) / motion.duration, 0, 1)
        progress = motion.target + (motion.from - motion.target) * (1 - t) ^ 3
        if t >= 1 then
            motion = nil
            if progress == 0 then seats = nil end
            schedule()
        end
        redraw = true
    end
    if redraw then render() end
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

noctalia.setUpdateInterval(interval)
barWidget.setVisible(false)
noctalia.runAsync({ "blastirc", "--activity-path" }, function(result)
    if result.exitCode ~= 0 or result.stdoutTruncated or result.timedOut then return end
    path = string.match(result.stdout, "^(/[^%c]+)%s*$")
    if path then update() end
end)
