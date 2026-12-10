-- life.lua - Conway's Game of Life: a glider and a blinker, generation
-- by generation.
--   run lua life.lua          (or: run lua life.lua 30   for 30 generations)

local W, H = 30, 14
local generations = tonumber(arg and arg[1]) or 12

local grid = {}
for y = 1, H do grid[y] = {} for x = 1, W do grid[y][x] = false end end
local function put(cells) for _, c in ipairs(cells) do grid[c[2]][c[1]] = true end end
put({ {2,1}, {3,2}, {1,3}, {2,3}, {3,3} })        -- a glider
put({ {20,6}, {21,6}, {22,6} })                   -- a blinker
put({ {12,10}, {13,10}, {12,11}, {13,11} })       -- a block (it never changes)

local function neighbours(x, y)
  local n = 0
  for dy = -1, 1 do
    for dx = -1, 1 do
      if not (dx == 0 and dy == 0) then
        local nx, ny = (x + dx - 1) % W + 1, (y + dy - 1) % H + 1   -- wraps around
        if grid[ny][nx] then n = n + 1 end
      end
    end
  end
  return n
end

local function show(gen)
  local alive, rows = 0, {}
  for y = 1, H do
    local row = {}
    for x = 1, W do
      row[x] = grid[y][x] and "O" or "."
      if grid[y][x] then alive = alive + 1 end
    end
    rows[y] = table.concat(row)
  end
  print(string.format("Generation %d (%d alive)", gen, alive))
  print(table.concat(rows, "\n"))
  print()
end

for gen = 0, generations do
  show(gen)
  local next = {}
  for y = 1, H do
    next[y] = {}
    for x = 1, W do
      local n = neighbours(x, y)
      next[y][x] = (n == 3) or (grid[y][x] and n == 2)
    end
  end
  grid = next
end
print("Life goes on - on Kovalen.")
