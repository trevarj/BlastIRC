local activity = {}

function activity.fresh(timestamp)
    local age = noctalia.nowMs() - (timestamp or 0)
    return age >= 0 and age < 7000
end

local function logoImage(theme, state, size)
    return ui.image({ key = "tray", path = `tray-{theme}-{state}.png`,
        width = size, height = size, fit = "contain" })
end

function activity.logo(data, size)
    local theme = if noctalia.isDarkMode() then "dark" else "light"
    local state = if data and data.mentions > 0 then "mention"
        elseif data and data.total > 0 then "unread" else "idle"
    return logoImage(theme, state, size)
end

function activity.trayLogo(data, size)
    local dark = noctalia.isDarkMode()
    local theme = if dark then "dark" else "light"
    local mention, count = data.mentions > 0, data.unread
    if not mention then
        if count <= 0 then return logoImage(theme, "idle", size) end
        if count > 99 then return logoImage(theme, "overflow", size) end
    end
    local text = if mention then "@" else tostring(count)
    local color = if mention then (if dark then "#b4232d" else "#ff786e")
        else (if dark then "#174ea6" else "#78bdff")
    return ui.row({ key = "tray", width = size, height = size, gap = -size, align = "start" }, {
        logoImage(theme, "bubble", size),
        ui.row({ width = size, height = size * 7 / 8, align = "center", justify = "center" }, {
            ui.label({ text = text, color = color, fontFamily = "sans-serif", fontWeight = "bold",
                fontSize = if #text == 1 then 11 else 9,
                baseline = "inkCentered", translateY = size / 32 }),
        }),
    })
end

function activity.summary(data)
    if not data then return "BlastIRC · Not connected" end
    if data.total == 0 and data.unread == 0 and data.mentions == 0 then return "BlastIRC · No unread chats" end
    return `{data.total} {if data.total == 1 then "chat" else "chats"} · {data.unread} unread · {data.mentions} {if data.mentions == 1 then "mention" else "mentions"}`
end

function activity.title(chat)
    local text = `{chat.title} · {chat.network} · {chat.unread} unread`
    if chat.mentions > 0 then text ..= ` · @{chat.mentions}` end
    return text
end

local function executable()
    local path = noctalia.getConfig("executable")
    return if type(path) == "string" and string.sub(path, 1, 1) == "/" then path else "blastirc"
end

function activity.path(callback)
    return noctalia.runAsync({ executable(), "--activity-path" }, callback)
end

function activity.run(data, action, callback)
    if not data then
        return action == "open" and noctalia.runAsync({ executable() }, callback)
    end
    return noctalia.runAsync({ executable(), "--activity-action", data.session, action }, callback)
end

return activity
