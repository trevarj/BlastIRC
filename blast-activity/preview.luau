local activity = require("./activity.luau")
local request, hovered

local function channel()
    local active = noctalia.state.get("preview")
    if not active or active.token ~= request.token or not activity.fresh(noctalia.state.get("seen")) then
        return nil
    end
    local data = noctalia.state.get("activity")
    if not data or data.session ~= request.session then return nil end
    for _, chat in ipairs(data.chats) do
        if chat.id == request.id and not chat.direct then return chat, data.previewAvailability end
    end
    return nil
end

local function openLine(target)
    local chat = request and channel()
    if chat and chat.lineTargets and table.find(chat.lineTargets, target) and activity.run(request, target) then
        panel.close()
    end
end

local function render()
    if not request then return end
    local chat, availability = channel()
    if not chat then
        panel.close()
        return
    end
    local counts = `{chat.network} · {chat.unread} unread`
    if chat.mentions > 0 then counts ..= ` · {chat.mentions} {if chat.mentions == 1 then "mention" else "mentions"}` end
    local children = {
        ui.row({ align = "center", gap = 9 }, {
            activity.logo(nil, 22),
            ui.column({ gap = 2 }, {
                ui.label({ text = chat.title, fontSize = 17, fontWeight = "bold", maxWidth = 294, maxLines = 1 }),
                ui.label({ text = counts, fontSize = 12, color = "on_surface_variant", maxWidth = 294, maxLines = 1 }),
            }),
        }),
        ui.separator({ color = "outline_variant" }),
    }
    if #chat.lines == 0 then
        local text = if availability == "available" then "No recent unread messages to preview"
            elseif availability == "disabled" then "Channel previews are off"
            else "No message previews available"
        local detail = if availability == "disabled"
            then "Enable channel previews in BlastIRC → Settings → Data & Storage → Desktop integration."
            elseif availability == "unavailable" then "Previews require a verified active, unlocked session."
            else nil
        table.insert(children, ui.label({ text = text, fontWeight = "semibold" }))
        if detail then
            table.insert(children, ui.label({
                text = detail, fontSize = 12, color = "on_surface_variant", maxWidth = 320, maxLines = 4,
            }))
        end
    else
        for i, line in ipairs(chat.lines) do
            -- Ordinary excerpts use "nick: text". Keep /me excerpts intact.
            local sender, body = string.match(line, "^([^%s:]+): (.*)$")
            local stamp = chat.lineTimes and chat.lineTimes[i]
            local clock = if stamp and stamp > 0 then ui.label({
                text = noctalia.formatTime("%H:%M", stamp), fontSize = 11, color = "on_surface_variant",
            }) else nil
            local message = {}
            if sender then
                local name = ui.label({ text = sender, fontSize = 12, fontWeight = "semibold",
                    color = "primary", maxWidth = if clock then 254 else 304, maxLines = 1, flexGrow = 1 })
                table.insert(message, if clock then ui.row({ gap = 8, align = "center" }, { name, clock }) else name)
                table.insert(message, ui.label({ text = body, fontSize = 13, maxWidth = 304, maxLines = 3 }))
            else
                local action = ui.label({ text = line, fontSize = 13, flexGrow = 1,
                    maxWidth = if clock then 254 else 304, maxLines = 3 })
                table.insert(message, if clock then ui.row({ gap = 8 }, { action, clock }) else action)
            end
            local target = chat.lineTargets and chat.lineTargets[i]
            table.insert(children, ui.column({ key = target or tostring(i), gap = 2, paddingH = 8, paddingV = 4,
                fill = if target and target == hovered then "surface_container_high" else "surface_container",
                radius = 6, onHover = if target then "onPreviewHover" else nil,
                onClick = if target then function() openLine(target) end else nil }, message))
        end
    end
    panel.render(ui.column({ key = "preview", gap = 6, align = "stretch",
        onHover = "onPreviewHover" }, children))
end

function onPreviewHover(state, key)
    if not request then return end
    local active = noctalia.state.get("preview")
    if not active or active.token ~= request.token then return end
    local before = hovered
    if state == true or state == "true" then
        hovered = key
        noctalia.state.set("previewPointer", request.token)
    elseif hovered == key then
        hovered = nil
        if noctalia.state.get("previewPointer") == request.token then
            noctalia.state.set("previewPointer", false)
        end
    end
    if before ~= hovered and ((before and before ~= "preview") or (hovered and hovered ~= "preview")) then
        render()
    end
end

function onOpen()
    request = noctalia.state.get("preview")
    if not request then
        panel.close()
        return
    end
    panel.setWantsSecondTicks(true)
    render()
end

function onClose()
    if not request then return end
    local active = noctalia.state.get("preview")
    if active and active.token == request.token then noctalia.state.set("preview", false) end
    if noctalia.state.get("previewPointer") == request.token then noctalia.state.set("previewPointer", false) end
    request, hovered = nil, nil
end

function update()
    if request and not activity.fresh(noctalia.state.get("seen")) then panel.close() end
end

noctalia.state.watch("preview", render)
noctalia.state.watch("activity", render)
