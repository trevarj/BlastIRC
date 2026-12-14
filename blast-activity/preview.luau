local activity = require("./activity.luau")
local request

local function channel()
    local active = noctalia.state.get("preview")
    if not active or active.token ~= request.token or not activity.fresh(noctalia.state.get("seen")) then
        return nil
    end
    local data = noctalia.state.get("activity")
    if not data or data.session ~= request.session then return nil end
    for _, chat in ipairs(data.chats) do
        if chat.id == request.id and not chat.direct then return chat end
    end
    return nil
end

local function render()
    if not request then return end
    local chat = channel()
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
        table.insert(children, ui.label({ text = "No message previews available", fontWeight = "semibold" }))
        table.insert(children, ui.label({
            text = "To show unread channel messages while unlocked, enable channel previews in BlastIRC → Settings → Data & Storage → Desktop integration.",
            fontSize = 12, color = "on_surface_variant", maxWidth = 320, maxLines = 4,
        }))
    else
        for i, line in ipairs(chat.lines) do
            -- Ordinary excerpts use "nick: text". Keep /me excerpts intact.
            local sender, body = string.match(line, "^([^%s:]+): (.*)$")
            local message = {}
            if sender then
                table.insert(message, ui.label({ text = sender, fontSize = 12, fontWeight = "semibold",
                    color = "primary", maxWidth = 304, maxLines = 1 }))
            end
            table.insert(message, ui.label({ text = body or line, fontSize = 13, maxWidth = 304, maxLines = 3 }))
            table.insert(children, ui.column({ key = tostring(i), gap = 2, paddingH = 8, paddingV = 4,
                fill = "surface_container", radius = 6 }, message))
        end
    end
    panel.render(ui.column({ gap = 6, align = "stretch" }, children))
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
    local active = noctalia.state.get("preview")
    if request and active and active.token == request.token then noctalia.state.set("preview", false) end
    request = nil
end

function update()
    if request and not activity.fresh(noctalia.state.get("seen")) then panel.close() end
end

noctalia.state.watch("preview", render)
noctalia.state.watch("activity", render)
