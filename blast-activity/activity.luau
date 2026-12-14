local activity = {}

function activity.fresh(timestamp)
    local age = noctalia.nowMs() - (timestamp or 0)
    return age >= 0 and age < 7000
end

function activity.logo(data, size)
    local theme = if noctalia.isDarkMode() then "dark" else "light"
    local state = if data and data.mentions > 0 then "mention"
        elseif data and data.total > 0 then "unread" else "idle"
    return ui.image({ key = "tray", path = `tray-{theme}-{state}.png`,
        width = size, height = size, fit = "contain" })
end

function activity.summary(data)
    if not data then return "BlastIRC · Not connected" end
    if data.total == 0 and data.mentions == 0 then return "BlastIRC · No unread chats" end
    return `{data.total} {if data.total == 1 then "chat" else "chats"} · {data.unread} unread · {data.mentions} {if data.mentions == 1 then "mention" else "mentions"}`
end

function activity.title(chat)
    local text = `{chat.title} · {chat.network} · {chat.unread} unread`
    if chat.mentions > 0 then text ..= ` · @{chat.mentions}` end
    return text
end

function activity.run(data, action)
    if not data then
        if action == "open" then noctalia.runAsync({ "blastirc" }) end
        return
    end
    noctalia.runAsync({ "blastirc", "--activity-action", data.session, action })
end

return activity
