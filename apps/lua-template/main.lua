-- The template for an app written in Lua (TK6). Copy the folder, then
-- change it: docs/APPS-SDK.md "Apps in Lua" says how to build and pack it,
-- user/musl/kuilua/kuilua.h what a script can use, docs/KUI_CATALOG.md
-- every element and property.
--
-- An app is a table: its window, then four functions. The state is one
-- plain table; view draws it, update changes it. kui does the rest:
-- keyboard use, scaling, both themes, the meaning tree that screen
-- readers and agents read, and undo.
local app = {
  title = "My App",   -- the window's title
  width = 420,        -- its first size, in pixels at 100%
  height = 280,
  undo = true,        -- Ctrl+Z and Ctrl+Y; the state must be plain data
}

-- The state when the app starts.
function app.init()
  return { name = "", greeted = 0 }
end

-- What the window shows for a state. Every element has a `key`, unique
-- among its siblings: kui keeps focus and animations by it, and a path of
-- keys names it in a self-test ("page/greet"). `msg` names the message an
-- element sends.
function app.view(ui, s)
  ui:column({ key = "page", width = "*", height = "*", pad = 24, gap = 12 }, function()
    ui:text("Hello", { key = "title", font = "title" })
    ui:field(s.name, { key = "name", width = "*", msg = "name", max_length = 60,
                       placeholder = "Your name", name = "Your name" })
    ui:row({ key = "actions", gap = 8 }, function()
      ui:button("Greet", { key = "greet", variant = "primary", msg = "greet",
                           disabled = s.name == "" })
      ui:button("Clear", { key = "clear", msg = "clear", disabled = s.name == "" })
    end)
    if s.greeted > 0 then
      ui:text("Hello, " .. s.name .. "!", { key = "hello", wrap = true, width = "*" })
    end
  end)
end

-- A message changes the state. msg.name is the element's `msg`; msg.text
-- a field's text; msg.source says who acted: "person", "program" or
-- "agent". ctl:undoable() marks a step Ctrl+Z can take back (who made it
-- is kept: an agent's step is shown as the agent's).
function app.update(s, msg, ctl)
  if msg.name == "name" then
    s.name = msg.text or ""
    s.greeted = 0
  elseif msg.name == "greet" and s.name ~= "" then
    s.greeted = s.greeted + 1
    ctl:undoable()
  elseif msg.name == "clear" then
    s.name, s.greeted = "", 0
    ctl:undoable()
  end
end

-- `PROGRAM --selftest` runs this without a window (the build's tests and
-- `apps check` run it too). Act as a person would, check the state and
-- the meaning tree, and keep a hash of the window: when the look changes
-- on purpose, look at the new picture (--golden-out DIR saves it) and
-- paste its hash here.
function app.selftest(t)
  t:type("page/name", "Ada")
  t:press("page/actions/greet")
  t:check(t:state().greeted == 1, "greeted once")
  t:check(t:meaning():find("Hello, Ada!") ~= nil, "the greeting is in the meaning tree")
  t:press("page/actions/clear")
  t:check(t:state().name == "", "cleared")
  t:undo()
  t:check(t:state().name == "Ada", "undo brings the name back")
  -- An app runs in its own folder: its own files open by their plain names.
  local own = io.open("main.lua")
  t:check(own ~= nil, "it runs in its own folder")
  if own then own:close() end
  local px = t:pixels(420, 280, "lua-template")
  t:check(px == "4012e77b22183fae", "the window, pixel for pixel: " .. px)
end

return app
