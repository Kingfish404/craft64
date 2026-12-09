local function fib(n)
    if n < 2 then return n end
    return fib(n - 1) + fib(n - 2)
end

local stream = coroutine.wrap(function()
    for i = 1, 180 do
        coroutine.yield(("sensor-%02d:%d"):format(i % 13, (i * 17) % 101))
    end
end)
local totals, keys = {}, {}
for record in stream do
    local key, sample = record:match("^(sensor%-%d+):(%d+)$")
    if not totals[key] then keys[#keys + 1] = key end
    totals[key] = (totals[key] or 0) + tonumber(sample)
end
table.sort(keys)
for i, key in ipairs(keys) do
    io.write(("%s=%d%s"):format(key, totals[key], i % 4 == 0 and "\n" or " "))
end
local retained = {}
for i = 1, 600 do
    local obj = {i, tostring(i):rep(4), {i / 8}}
    if i % 23 == 0 then retained[#retained + 1] = obj end
    if i % 50 == 0 then collectgarbage("collect") end
end
print(("\nfib=%d retained=%d math=%.5f"):format(fib(14), #retained,
      math.sqrt(7) + math.sin(0.5) + retained[#retained][3][1]))
