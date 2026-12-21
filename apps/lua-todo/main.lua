-- To do: a list in Lua (TK6). Items can be added by the person or by an
-- agent acting for them; an agent's item says so, and Ctrl+Z takes back
-- whoever's step it was (docs/AI.md: honest state, undo).
local app = { title = "To do", width = 480, height = 360, undo = true }
local MAX = 200

function app.init() return { draft = "", items = {}, chosen = 0 } end

function app.view(ui, s)
  ui:column({ key = "todo", width = "*", height = "*", pad = 16, gap = 12 }, function()
    ui:text("To do", { key = "title", font = "title" })
    ui:row({ key = "entry", width = "*", gap = 8 }, function()
      ui:field(s.draft, { key = "draft", width = "*", msg = "draft", max_length = 120,
                          placeholder = "Something to do", name = "New item" })
      ui:button("Add", { key = "add", variant = "primary", msg = "add",
                         disabled = s.draft == "" or #s.items >= MAX })
    end)
    if #s.items == 0 then
      ui:empty({ key = "empty", title = "Nothing to do", hint = "Type something above.",
                 mark = "check" })
      return
    end
    ui:list({ key = "items", count = #s.items, value = s.chosen, msg = "choose",
              width = "*", height = "*", item_height = 36, name = "Items" }, function(i)
      local it = s.items[i]
      ui:item({ checked = i == s.chosen, gap = 10, align_y = "center", pad = { 8, 0, 4, 0 } },
              function()
        ui:checkbox("", { key = "done", checked = it.done, msg = "done", name = it.text })
        ui:text(it.text, { key = "text", width = "*", color = it.done and "text-3" or "text" })
        if it.by_agent then ui:badge("agent", { key = "by", name = "Added by an agent" }) end
        ui:button("", { key = "delete", variant = "icon", mark = "cross", msg = "delete",
                        name = "Delete " .. it.text })
      end)
    end)
  end)
end

function app.update(s, msg, ctl)
  if msg.name == "draft" then s.draft = msg.text or ""
  elseif msg.name == "add" and s.draft ~= "" and #s.items < MAX then
    s.items[#s.items + 1] = { text = s.draft, done = false, by_agent = msg.source == "agent" }
    s.draft = ""; ctl:undoable()
  elseif msg.name == "choose" then s.chosen = msg.value
  elseif msg.name == "done" and msg.place then
    s.items[msg.place].done = msg.value; ctl:undoable()
  elseif msg.name == "delete" and msg.place then
    table.remove(s.items, msg.place); s.chosen = 0; ctl:undoable()
  end
end

function app.selftest(t)
  t:frame(480, 360)
  for _, w in ipairs({ "Buy milk", "Call Ana" }) do
    t:type("todo/entry/draft", w); t:press("todo/entry/add")
  end
  t:as_agent(true); t:type("todo/entry/draft", "Book the train"); t:press("todo/entry/add")
  t:as_agent(false)
  t:check(t:undo_by() == "agent", "the last step is the agent's")
  local s = t:state()
  t:check(#s.items == 3 and s.items[3].by_agent and not s.items[1].by_agent, "who added what")
  t:press("todo/items/item-2/done")
  t:check(t:state().items[2].done, "the second is done")
  t:choose("todo/items", 3)
  t:check(t:state().chosen == 3, "a list's places start at 1")
  t:press("todo/items/item-1/delete")
  t:check(#t:state().items == 2 and t:state().items[1].text == "Call Ana", "delete the first")
  t:undo()
  t:check(#t:state().items == 3 and t:state().items[1].text == "Buy milk", "undo brings it back")
  t:check(t:meaning():find("Book the train") ~= nil, "the meaning tree names the items")
  local px = t:pixels(480, 360, "lua-todo")
  t:check(px == "96fe53959f4ae933", "the window, pixel for pixel: " .. px)
end

return app
