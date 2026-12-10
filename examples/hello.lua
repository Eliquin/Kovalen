-- hello.lua - Lua on Kovalen: strings, tables, functions, math and a file.
--   run lua hello.lua

print("Hello from " .. _VERSION .. " on Kovalen!")

-- A table of planets, sorted by size.
local planets = {
  { name = "Mercury", km = 4879 },  { name = "Venus",   km = 12104 },
  { name = "Earth",   km = 12742 }, { name = "Mars",    km = 6779 },
  { name = "Jupiter", km = 139820 },{ name = "Saturn",  km = 116460 },
}
table.sort(planets, function(a, b) return a.km > b.km end)
print("\nPlanets, biggest first:")
for i, p in ipairs(planets) do
  print(string.format("  %d. %-8s %7d km  %s", i, p.name, p.km,
                      string.rep("#", math.floor(p.km / 6000) + 1)))
end

-- Fibonacci with a closure that remembers what it computed.
local function memo_fib()
  local known = { [0] = 0, [1] = 1 }
  local function fib(n)
    if known[n] == nil then known[n] = fib(n - 1) + fib(n - 2) end
    return known[n]
  end
  return fib
end
local fib = memo_fib()
print("\nfib(90) = " .. fib(90))

-- Count the words of a sentence.
local text = "the quick brown fox jumps over the lazy dog the end"
local counts = {}
for word in text:gmatch("%a+") do counts[word] = (counts[word] or 0) + 1 end
print("'the' appears " .. counts["the"] .. " times")

-- Write a file and read it back.
local name = "/tmp/kovalen-lua-test.txt"
local f = assert(io.open(name, "w"))
f:write("Written by Lua on Kovalen at ", os.date("%Y-%m-%d %H:%M:%S"), "\n")
f:close()
for line in io.lines(name) do print("\nFrom the file: " .. line) end
os.remove(name)
