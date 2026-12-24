-- Counter: Kovalen UI's first example, written in Lua (TK6). It draws
-- exactly the pixels of the C counter (user/programs/kui_examples.h).
local app = { title = "Counter", width = 400, height = 300, undo = true }

function app.init() return { count = 0, timer = 0 } end

function app.view(ui, s)
  ui:column({ key = "counter", width = "*", height = "*", pad = 24, gap = 16,
              align_x = "center", align_y = "center" }, function()
    ui:text(s.count, { key = "count", font = "display" })
    ui:row({ key = "buttons", gap = 8 }, function()
      ui:button("Add one", { key = "add", variant = "primary", msg = "add" })
      ui:button("Reset", { key = "reset", msg = "reset", disabled = s.count == 0 })
    end)
    ui:row({ key = "history", gap = 8 }, function()
      ui:button("Undo", { key = "undo", variant = "flat", msg = "undo" })
      ui:button("Redo", { key = "redo", variant = "flat", msg = "redo" })
    end)
    ui:switch("Count by itself", { key = "auto", checked = s.timer ~= 0, msg = "auto" })
  end)
end

function app.update(s, msg, ctl)
  if msg.name == "add" then s.count = s.count + 1; ctl:undoable()
  elseif msg.name == "reset" then s.count = 0; ctl:undoable()
  elseif msg.name == "undo" then ctl:undo()
  elseif msg.name == "redo" then ctl:redo()
  elseif msg.name == "auto" and s.timer ~= 0 then ctl:stop_timer(s.timer); s.timer = 0
  elseif msg.name == "auto" then s.timer = ctl:timer(1000, "tick", true)
  elseif msg.name == "tick" and msg.value == s.timer then s.count = s.count + 1
  end
end

function app.selftest(t)
  for _ = 1, 3 do t:press("counter/buttons/add") end
  t:check(t:state().count == 3, "three presses count three")
  t:press("counter/history/undo")
  t:check(t:state().count == 2, "undo takes one back")
  t:press("counter/history/redo")
  t:check(t:state().count == 3, "redo does it again")
  t:press("counter/auto")
  t:tick(1000); t:tick(1000)
  t:check(t:state().count == 5, "it counts by itself, one a second")
  t:press("counter/auto")
  local px = t:pixels(400, 300, "lua-counter")
  t:check(px == "0e2f3cd5865185c9", "the window, pixel for pixel: " .. px)
  -- A long history: kui keeps 100 steps, and the binding's copies follow
  -- it past its own sweep (K641: a copy kui still needed was dropped).
  for _ = 1, 300 do t:press("counter/buttons/add") end
  local c0 = t:state().count
  for _ = 1, 150 do t:press("counter/history/undo") end
  t:check(t:state().count == c0 - 100, "100 steps come back, no more: " .. t:state().count)
  for _ = 1, 150 do t:press("counter/history/redo") end
  t:check(t:state().count == c0, "and are done again: " .. t:state().count)
end

return app
