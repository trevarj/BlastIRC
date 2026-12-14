local activity = require("./activity.luau")
local opened, online = false, false

local function render()
    if not opened then return end
    local data = noctalia.state.get("activity")
    if not data or not data.session or not activity.fresh(noctalia.state.get("seen")) then data = nil end
    online = data ~= nil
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
        ui.button({ text = "Open BlastIRC", onClick = function() run("open") end }),
        ui.button({ text = "Jump to next mention", enabled = online and data.mentions > 0,
            onClick = function() run("mention") end }),
    }
    if data and #data.chats > 0 then
        local rows = {}
        for _, chat in ipairs(data.chats) do
            table.insert(rows, ui.button({ key = chat.id, text = activity.title(chat), variant = "ghost",
                contentAlign = "start", tooltip = `Open {chat.title} on {chat.network}`,
                onClick = function() run(chat.id) end }))
        end
        table.insert(children, ui.scroll({ height = math.min(226, #rows * 40), gap = 2 }, rows))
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
    panel.setWantsSecondTicks(true)
    render()
end

function onClose()
    opened = false
end

function update()
    if online and not activity.fresh(noctalia.state.get("seen")) then render() end
end

noctalia.state.watch("activity", render)
